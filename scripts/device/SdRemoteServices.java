import android.app.ActivityManager;
import android.app.IServiceConnection;
import android.content.*;
import android.content.pm.*;
import android.os.*;
import java.util.*;
import java.util.concurrent.*;

/** Starts declared secondary processes and binds through real kernel Binder. */
public final class SdRemoteServices {
    private static final Object lock=new Object();
    private static final HashMap<String,IBinder> endpoints=new HashMap<String,IBinder>();
    private static final HashMap<String,Object> starters=new HashMap<String,Object>();
    private static final IdentityHashMap<IBinder,ArrayList<Connection>> connections=new IdentityHashMap<IBinder,ArrayList<Connection>>();
    private static final Set<IBinder> deathLinked=Collections.newSetFromMap(new IdentityHashMap<IBinder,Boolean>());
    private static ExecutorService newDaemonPool(int maxThreads,final String prefix,int queueCap){
        final java.util.concurrent.atomic.AtomicInteger seq=new java.util.concurrent.atomic.AtomicInteger();
        BlockingQueue<Runnable> q=queueCap>0?new LinkedBlockingQueue<Runnable>(queueCap):new LinkedBlockingQueue<Runnable>();
        ThreadPoolExecutor pool=new ThreadPoolExecutor(maxThreads,maxThreads,30L,TimeUnit.SECONDS,q,new ThreadFactory(){
            public Thread newThread(Runnable r){
                Thread t=new Thread(r,prefix+"-"+seq.incrementAndGet());
                t.setDaemon(true);
                return t;
            }
        });
        pool.allowCoreThreadTimeOut(true);
        return pool;
    }
    private static final ExecutorService lifecycleWorkers=newDaemonPool(8,"SdRemoteSvc-Life",0);
    private static final ExecutorService unbindWorkers=newDaemonPool(2,"SdRemoteSvc-Unbind",0);
    private static final ExecutorService processInfoWorkers=newDaemonPool(8,"SdRemoteSvc-ProcInfo",64);
    private static final long PROCESS_INFO_FRESH_NS=100_000_000L;
    private static final long PROCESS_INFO_REFRESH_TIMEOUT_MS=250L;
    private static final long PROCESS_INFO_MISS_TIMEOUT_MS=1000L;
    private static final class CachedProcess {
        ActivityManager.RunningAppProcessInfo info;
        long updatedNs;
        boolean fresh;
        Future<ActivityManager.RunningAppProcessInfo> inFlight;
    }
    private static final IdentityHashMap<IBinder,CachedProcess> processCache=new IdentityHashMap<IBinder,CachedProcess>();
    private static final class Connection {final IServiceConnection callback;final ServiceInfo info;volatile boolean active=true;volatile IBinder endpoint;Connection(IServiceConnection callback,ServiceInfo info){this.callback=callback;this.info=info;}}
    private static void check(String caller,int user){if(!SdApkPackage.NAME.equals(caller)||user!=android.os.Process.myUid()/100000)throw new SecurityException("Remote Service caller differs");}
    private static String endpointKey(ServiceInfo info){
        String pkg=info.packageName!=null?info.packageName:SdApkPackage.NAME;
        String proc=info.processName!=null?info.processName:pkg;
        return pkg+"|"+proc;
    }
    private static ServiceInfo resolve(Intent intent,String type){List<ResolveInfo> result=SdApkPackage.resolveServices(intent,type,0);return result.isEmpty()?null:result.get(0).serviceInfo;}
    public static boolean isRemote(Intent intent,String type){
        ServiceInfo info=resolve(intent,type);
        if(info==null)return false;
        if(info.packageName!=null&&!SdApkPackage.NAME.equals(info.packageName))return true;
        return info.processName!=null&&!info.processName.equals(SdApkPackage.processName());
    }
    private static void linkEndpointDeath(final String key,final IBinder bound)throws RemoteException{
        synchronized(lock){
            endpoints.put(key,bound);
            if(!deathLinked.add(bound))return;
        }
        try{
            bound.linkToDeath(new IBinder.DeathRecipient(){public void binderDied(){ArrayList<Connection> targets=new ArrayList<Connection>();synchronized(lock){deathLinked.remove(bound);if(endpoints.get(key)==bound)endpoints.remove(key);for(ArrayList<Connection> list:connections.values())for(Connection connection:list)if(connection.active&&connection.endpoint==bound)targets.add(connection);}for(Connection connection:targets)if(connection.active)try{connection.callback.connected(new ComponentName(connection.info.packageName,connection.info.name),null,true);}catch(RemoteException ignored){}}},0);
        }catch(RemoteException dead){
            synchronized(lock){deathLinked.remove(bound);if(endpoints.get(key)==bound)endpoints.remove(key);}
            throw dead;
        }
    }
    private static IBinder cached(ServiceInfo info)throws RemoteException{
        String pkg=info.packageName!=null?info.packageName:SdApkPackage.NAME;
        String proc=info.processName!=null?info.processName:pkg;
        String key=endpointKey(info);
        synchronized(lock){IBinder current=endpoints.get(key);if(current!=null&&current.isBinderAlive())return current;}
        IBinder endpoint=SdKernelServices.registry().checkService(SdKernelServices.processName(pkg,proc));
        if(endpoint!=null&&endpoint.isBinderAlive()){linkEndpointDeath(key,endpoint);return endpoint;}return null;
    }
    private static IBinder ensure(ServiceInfo info)throws Exception{
        String pkg=info.packageName!=null?info.packageName:SdApkPackage.NAME;
        String proc=info.processName!=null?info.processName:pkg;
        String key=endpointKey(info);
        Object gate;synchronized(lock){gate=starters.get(key);if(gate==null){gate=new Object();starters.put(key,gate);}}
        synchronized(gate){
            IBinder endpoint=cached(info);if(endpoint!=null)return endpoint;
            org.saildroid.host.HostApi.startService(pkg,info.name,proc);
            endpoint=SdProcessStartup.awaitEndpoint(SdKernelServices.processName(pkg,proc),"Service process did not publish its endpoint: "+proc);
            linkEndpointDeath(key,endpoint);
            System.err.println("SDSERVICE=remote_process_ready|package="+pkg+"|process="+proc);return endpoint;
        }
    }
    private interface Writer {void write(Parcel data);}
    private static Parcel transact(IBinder endpoint,int code,Writer writer)throws RemoteException{
        Parcel data=Parcel.obtain(),reply=Parcel.obtain();
        try{
            data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
            writer.write(data);
            if(!endpoint.transact(code,data,reply,0))throw new RemoteException("Private Service endpoint rejected transaction");
            reply.readException();
            return reply;
        }catch(Throwable failure){
            reply.recycle();
            if(failure instanceof RemoteException)throw(RemoteException)failure;
            if(failure instanceof RuntimeException)throw(RuntimeException)failure;
            if(failure instanceof Error)throw(Error)failure;
            throw new IllegalStateException(failure);
        }finally{data.recycle();}
    }
    private static void removeConnection(Connection connection){
        connection.active=false;
        synchronized(lock){
            ArrayList<Connection> list=connections.get(connection.callback.asBinder());
            if(list!=null){
                list.remove(connection);
                if(list.isEmpty())connections.remove(connection.callback.asBinder());
            }
        }
    }
    private static void sendUnbind(final IBinder endpoint,final IServiceConnection callback){
        try{
            Parcel reply=transact(endpoint,SdServiceEndpoint.UNBIND,new Writer(){public void write(Parcel data){data.writeStrongBinder(callback.asBinder());}});
            reply.recycle();
        }catch(RemoteException failure){
            System.err.println("SDSERVICE=remote_unbind_dead");
        }
    }
    private static void intent(Parcel data,Intent intent,String type){intent.writeToParcel(data,0);data.writeString(type);}
    public static int bind(final Intent intent,final String type,final IServiceConnection callback,final int flags,final String caller,final int user){
        check(caller,user);if(intent==null||callback==null)return 0;final ServiceInfo info=resolve(intent,type);if(info==null||!SdKernelServices.enabled())return 0;
        final boolean autoCreate=(flags&Context.BIND_AUTO_CREATE)!=0;
        if(!autoCreate)try{if(cached(info)==null)return 0;}catch(RemoteException failure){return 0;}
        final Intent intentCopy=new Intent(intent);
        final Connection connection=new Connection(callback,info);synchronized(lock){ArrayList<Connection> list=connections.get(callback.asBinder());if(list==null){list=new ArrayList<Connection>();connections.put(callback.asBinder(),list);}list.add(connection);}
        lifecycleWorkers.execute(new Runnable(){public void run(){try{
            IBinder endpoint=autoCreate?ensure(info):cached(info);
            if(endpoint==null){removeConnection(connection);return;}
            synchronized(connection){if(!connection.active)return;connection.endpoint=endpoint;}
            Parcel reply=transact(endpoint,SdServiceEndpoint.BIND,new Writer(){public void write(Parcel data){intent(data,intentCopy,type);data.writeStrongBinder(callback.asBinder());data.writeInt(flags);data.writeString(caller);data.writeInt(user);}});
            boolean accepted;
            try{accepted=reply.readInt()==1;}finally{reply.recycle();}
            if(!accepted){
                System.err.println("SDSERVICE=remote_bind_declined|class="+info.name+"|flags="+flags);
                removeConnection(connection);
                return;
            }
            if(!connection.active){
                final IBinder ep=endpoint;
                unbindWorkers.execute(new Runnable(){public void run(){sendUnbind(ep,callback);}});
            }
        }catch(Exception failure){
            if(failure instanceof InterruptedException)Thread.currentThread().interrupt();
            boolean wasActive=connection.active;
            removeConnection(connection);
            System.err.println("SDSERVICE=remote_bind_failed|class="+info.name+"|type="+failure.getClass().getName());
            failure.printStackTrace();
            if(wasActive)try{callback.connected(new ComponentName(info.packageName,info.name),null,true);}catch(RemoteException ignored){}
        }}});return 1;
    }
    public static boolean unbind(final IServiceConnection callback){
        if(callback==null)return false;
        final ArrayList<Connection> group;synchronized(lock){group=connections.remove(callback.asBinder());if(group==null)return false;for(Connection connection:group)connection.active=false;}
        unbindWorkers.execute(new Runnable(){public void run(){Set<IBinder> sent=Collections.newSetFromMap(new IdentityHashMap<IBinder,Boolean>());for(Connection connection:group){IBinder ep=connection.endpoint;if(ep==null||!sent.add(ep))continue;sendUnbind(ep,callback);}}});return true;
    }
    public static ComponentName start(final Intent intent,final String type,final boolean foreground,final String caller,final int user){
        check(caller,user);if(intent==null)return null;final ServiceInfo info=resolve(intent,type);if(info==null||!SdKernelServices.enabled())return null;
        final Intent intentCopy=new Intent(intent);
        lifecycleWorkers.execute(new Runnable(){public void run(){try{Parcel reply=transact(ensure(info),SdServiceEndpoint.START,new Writer(){public void write(Parcel data){intent(data,intentCopy,type);data.writeInt(foreground?1:0);data.writeString(caller);data.writeInt(user);}});try{if(reply.readInt()==0)throw new IllegalStateException("Remote start rejected");}finally{reply.recycle();}}catch(Exception failure){if(failure instanceof InterruptedException)Thread.currentThread().interrupt();System.err.println("SDSERVICE=remote_start_failed|class="+info.name);failure.printStackTrace();}}});return new ComponentName(info.packageName,info.name);
    }
    public static int stop(final Intent intent,final String type,final int user)throws RemoteException{
        check(SdApkPackage.NAME,user);ServiceInfo info=resolve(intent,type);if(info==null||!SdKernelServices.enabled())return 0;IBinder endpoint=cached(info);if(endpoint==null)return 0;
        Parcel reply=transact(endpoint,SdServiceEndpoint.STOP,new Writer(){public void write(Parcel data){intent(data,intent,type);data.writeInt(user);}});try{return reply.readInt();}finally{reply.recycle();}
    }
    public static IBinder peek(final Intent intent,final String type)throws RemoteException{
        ServiceInfo info=resolve(intent,type);if(info==null||!SdKernelServices.enabled())return null;IBinder endpoint=cached(info);if(endpoint==null)return null;
        Parcel reply=transact(endpoint,SdServiceEndpoint.PEEK,new Writer(){public void write(Parcel data){intent(data,intent,type);}});try{return reply.readStrongBinder();}finally{reply.recycle();}
    }
    public static List<android.app.ActivityManager.RunningTaskInfo> tasks(final int maximum)throws RemoteException{
        if(!SdKernelServices.enabled()||maximum<=0)return new ArrayList<android.app.ActivityManager.RunningTaskInfo>();
        String process=SdApkPackage.applicationInfo().processName;
        IBinder endpoint=SdKernelServices.registry().checkService(SdKernelServices.processName(SdApkPackage.NAME,process));
        if(endpoint==null)return new ArrayList<android.app.ActivityManager.RunningTaskInfo>();
        Parcel reply=transact(endpoint,SdServiceEndpoint.TASKS,new Writer(){public void write(Parcel data){data.writeInt(maximum);}});
        try{return reply.createTypedArrayList(android.app.ActivityManager.RunningTaskInfo.CREATOR);}finally{reply.recycle();}
    }
    private static final int LIST_BY_PREFIX_TRANSACTION = 0x5f534450;
    private static ArrayList<IBinder> listProcessEndpoints(String prefix,String self)throws RemoteException{
        IServiceManager registry=SdKernelServices.registry();
        IBinder remote=registry.asBinder();
        if(remote!=null){
            Parcel data=Parcel.obtain(),reply=Parcel.obtain();
            try{
                data.writeInterfaceToken("android.os.IServiceManager");
                data.writeString(prefix);
                data.writeString(self);
                if(remote.transact(LIST_BY_PREFIX_TRANSACTION,data,reply,0)){
                    int count=reply.readInt();
                    if(count>=0&&count<=1024){
                        ArrayList<IBinder> targets=new ArrayList<IBinder>(count);
                        for(int i=0;i<count;i++){
                            IBinder endpoint=reply.readStrongBinder();
                            if(endpoint!=null)targets.add(endpoint);
                        }
                        return targets;
                    }
                }
            }catch(RuntimeException unsupported){
                /* Legacy broker without LIST_BY_PREFIX_TRANSACTION; fall back below. */
            }finally{
                reply.recycle();
                data.recycle();
            }
        }
        ArrayList<IBinder> targets=new ArrayList<IBinder>();
        String[] names=registry.listServices(15);
        if(names!=null){
            for(String name:names){
                if(name==null||!name.startsWith(prefix)||name.equals(self))continue;
                IBinder endpoint=registry.checkService(name);
                if(endpoint!=null)targets.add(endpoint);
            }
        }
        return targets;
    }
    private static ActivityManager.RunningAppProcessInfo copyProcessInfo(ActivityManager.RunningAppProcessInfo src){
        ActivityManager.RunningAppProcessInfo copy=new ActivityManager.RunningAppProcessInfo();
        copy.processName=src.processName;
        copy.pid=src.pid;
        copy.uid=src.uid;
        copy.pkgList=src.pkgList==null?null:Arrays.copyOf(src.pkgList,src.pkgList.length);
        copy.flags=src.flags;
        copy.lastTrimLevel=src.lastTrimLevel;
        copy.importance=src.importance;
        copy.lru=src.lru;
        copy.importanceReasonCode=src.importanceReasonCode;
        copy.importanceReasonPid=src.importanceReasonPid;
        copy.importanceReasonComponent=src.importanceReasonComponent;
        copy.importanceReasonImportance=src.importanceReasonImportance;
        copy.processState=src.processState;
        return copy;
    }
    private static ActivityManager.RunningAppProcessInfo queryProcessInfo(IBinder endpoint,final String packageName){
        if(!endpoint.isBinderAlive())return null;
        try{
            Parcel reply=transact(endpoint,SdServiceEndpoint.PROCESS_INFO,new Writer(){public void write(Parcel data){data.writeString(packageName);}});
            try{
                if(reply.readInt()==0)return null;
                ActivityManager.RunningAppProcessInfo info=ActivityManager.RunningAppProcessInfo.CREATOR.createFromParcel(reply);
                if(info==null||info.processName==null||info.pkgList==null||info.pkgList.length==0||!packageName.equals(info.pkgList[0]))return null;
                return info;
            }finally{reply.recycle();}
        }catch(RemoteException | RuntimeException ignored){
            return null;
        }
    }
    private static final class PendingProcess {
        final IBinder endpoint;
        final CachedProcess entry;
        final Future<ActivityManager.RunningAppProcessInfo> future;
        final ActivityManager.RunningAppProcessInfo fallback;
        final long deadlineNs;
        PendingProcess(IBinder endpoint,CachedProcess entry,Future<ActivityManager.RunningAppProcessInfo> future,ActivityManager.RunningAppProcessInfo fallback,long deadlineNs){
            this.endpoint=endpoint;this.entry=entry;this.future=future;this.fallback=fallback;this.deadlineNs=deadlineNs;
        }
    }
    static void appendRunningProcesses(final String packageName,String selfProcess,int selfPid,List<ActivityManager.RunningAppProcessInfo> out)throws RemoteException{
        if(!SdKernelServices.enabled()||packageName==null||!packageName.equals(SdApkPackage.NAME))return;
        String currentName=(selfProcess!=null&&!selfProcess.isEmpty())?selfProcess:SdApkPackage.processName();
        String prefix="saidroid.process."+packageName+'.';
        String self=SdKernelServices.processName(packageName,currentName);
        ArrayList<IBinder> targets=listProcessEndpoints(prefix,self);
        ArrayList<IBinder> liveList=new ArrayList<IBinder>(targets.size());
        Set<IBinder> liveSet=Collections.newSetFromMap(new IdentityHashMap<IBinder,Boolean>());
        for(IBinder ep:targets)if(ep!=null&&ep.isBinderAlive()&&liveSet.add(ep))liveList.add(ep);
        synchronized(lock){
            Iterator<Map.Entry<IBinder,CachedProcess>> it=processCache.entrySet().iterator();
            while(it.hasNext()){
                IBinder key=it.next().getKey();
                if(!liveSet.contains(key)||!key.isBinderAlive())it.remove();
            }
        }
        if(liveList.isEmpty())return;
        long now=System.nanoTime();
        HashSet<Integer> seenPids=new HashSet<Integer>();
        if(selfPid>0)seenPids.add(selfPid);
        ArrayList<PendingProcess> pending=new ArrayList<PendingProcess>();
        for(final IBinder ep:liveList){
            ActivityManager.RunningAppProcessInfo ready=null;
            CachedProcess entry;
            Future<ActivityManager.RunningAppProcessInfo> future;
            ActivityManager.RunningAppProcessInfo fallback;
            synchronized(lock){
                entry=processCache.get(ep);
                if(entry!=null&&entry.info!=null&&entry.fresh&&(now-entry.updatedNs)<PROCESS_INFO_FRESH_NS){
                    ready=entry.info;
                    future=null;
                    fallback=null;
                }else{
                    if(entry==null){entry=new CachedProcess();processCache.put(ep,entry);}
                    fallback=entry.info;
                    if(entry.inFlight!=null&&!entry.inFlight.isDone()){
                        future=entry.inFlight;
                    }else{
                        final CachedProcess targetEntry=entry;
                        @SuppressWarnings("unchecked")
                        final Future<ActivityManager.RunningAppProcessInfo>[] holder=new Future[1];
                        try{
                            future=processInfoWorkers.submit(new Callable<ActivityManager.RunningAppProcessInfo>(){
                                public ActivityManager.RunningAppProcessInfo call(){
                                    ActivityManager.RunningAppProcessInfo fetched=queryProcessInfo(ep,packageName);
                                    synchronized(lock){
                                        if(fetched!=null){
                                            targetEntry.info=fetched;
                                            targetEntry.updatedNs=System.nanoTime();
                                            targetEntry.fresh=true;
                                        }else if(!ep.isBinderAlive()&&processCache.get(ep)==targetEntry){
                                            processCache.remove(ep);
                                        }
                                        if(holder[0]!=null&&targetEntry.inFlight==holder[0])targetEntry.inFlight=null;
                                    }
                                    return fetched;
                                }
                            });
                            holder[0]=future;
                            entry.inFlight=future;
                        }catch(RejectedExecutionException saturated){
                            future=null;
                            ready=fallback;
                        }
                    }
                }
            }
            if(ready!=null){
                if(ready.pid>0&&seenPids.add(ready.pid))out.add(copyProcessInfo(ready));
            }else if(future!=null){
                long budgetMs=fallback==null?PROCESS_INFO_MISS_TIMEOUT_MS:PROCESS_INFO_REFRESH_TIMEOUT_MS;
                pending.add(new PendingProcess(ep,entry,future,fallback,now+budgetMs*1_000_000L));
            }
        }
        boolean interrupted=false;
        for(PendingProcess item:pending){
            ActivityManager.RunningAppProcessInfo chosen=null;
            if(!interrupted){
                long remainingNs=item.deadlineNs-System.nanoTime();
                try{
                    if(item.future.isDone())chosen=item.future.get();
                    else if(remainingNs>0L)chosen=item.future.get(remainingNs,TimeUnit.NANOSECONDS);
                }catch(InterruptedException e){
                    interrupted=true;
                    Thread.currentThread().interrupt();
                }catch(TimeoutException | ExecutionException | CancellationException ignored){
                }
            }else if(item.future.isDone()){
                try{chosen=item.future.get();}catch(Exception ignored){}
            }
            if(item.future.isDone()){
                synchronized(lock){if(item.entry.inFlight==item.future)item.entry.inFlight=null;}
            }
            if(chosen==null&&item.fallback!=null&&item.endpoint.isBinderAlive()){
                chosen=item.fallback;
            }
            if(chosen!=null&&chosen.pid>0&&seenPids.add(chosen.pid)){
                out.add(copyProcessInfo(chosen));
            }
        }
    }
    public static void invalidateProcessCache(){
        synchronized(lock){
            for(CachedProcess entry:processCache.values()){
                entry.fresh=false;
            }
        }
    }
    public static void notifyFamilyState(final boolean foreground){
        invalidateProcessCache();
        if(!SdKernelServices.enabled())return;
        final String pkg=SdApkPackage.NAME;
        final String proc=SdApkPackage.processName();
        if(pkg==null||pkg.isEmpty())return;
        try{
            processInfoWorkers.execute(new Runnable(){public void run(){
                try{
                    String prefix="saidroid.process."+pkg+'.';
                    String self=SdKernelServices.processName(pkg,proc);
                    for(IBinder endpoint:listProcessEndpoints(prefix,self)){
                        if(endpoint==null||!endpoint.isBinderAlive())continue;
                        Parcel data=Parcel.obtain();
                        try{
                            data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
                            data.writeString(pkg);
                            data.writeInt(foreground?1:0);
                            endpoint.transact(SdServiceEndpoint.PROCESS_STATE_SYNC,data,null,IBinder.FLAG_ONEWAY);
                        }catch(RemoteException | RuntimeException ignored){
                        }finally{data.recycle();}
                    }
                }catch(RemoteException | RuntimeException ignored){
                }
            }});
        }catch(RejectedExecutionException ignored){
        }
    }
    public static void broadcast(Intent intent,String type,int result,String resultData,Bundle extras,String[] permissions,int user)throws RemoteException{
        check(SdApkPackage.NAME,user);
        if(!SdKernelServices.enabled()||intent==null)return;
        String prefix="saidroid.process."+SdApkPackage.NAME+'.';String self=SdKernelServices.processName(SdApkPackage.NAME,SdApkPackage.processName());
        for(IBinder endpoint:listProcessEndpoints(prefix,self)){
            Parcel data=Parcel.obtain();try{
                data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);intent.writeToParcel(data,0);data.writeString(type);data.writeInt(result);data.writeString(resultData);data.writeBundle(extras);data.writeStringArray(permissions);data.writeInt(user);data.writeString(SdApkPackage.NAME);
                if(!endpoint.transact(SdServiceEndpoint.BROADCAST,data,null,IBinder.FLAG_ONEWAY)){
                    System.err.println("SDBROADCAST=remote_endpoint_unavailable");
                }
            }catch(DeadObjectException exited){/* Endpoint death cleanup removes this process from the registry. */}
            catch(RemoteException | RuntimeException failure){
                System.err.println("SDBROADCAST=remote_send_failed|type="+failure.getClass().getName());
            }finally{data.recycle();}
        }
    }
}
