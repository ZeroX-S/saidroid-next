import android.app.ActivityManager;
import android.app.PendingIntent;
import android.content.IIntentReceiver;
import android.content.IIntentSender;
import android.content.Intent;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import android.os.Binder;
import android.os.Parcel;
import com.android.internal.os.IResultReceiver;
import java.util.ArrayList;
import java.util.Objects;

/** Application-owned, process-lifetime PendingIntent tokens. No external
 * notification/alarm service receives these tokens. Dispatch uses the same
 * application Activity/Service/Broadcast backends as immediate requests. */
final class SdPendingIntents {
    private static final int SIP_IDENTITY = IBinder.FIRST_CALL_TRANSACTION + 0x534950;
    private static final String SIP_IDENTITY_DESCRIPTOR = "org.saildroid.PendingIntentIdentity";
    private final SdActivityManagerService owner;
    private final ArrayList<Token> active = new ArrayList<Token>();
    SdPendingIntents(SdActivityManagerService owner) { this.owner = owner; }

    private final class Token extends IIntentSender.Stub {
        final int type, requestCode, flags, user;
        final String packageName, resolvedType;
        Intent intent;
        boolean canceled;
        final ArrayList<IResultReceiver> listeners = new ArrayList<IResultReceiver>();
        Token(int type, String name, int requestCode, Intent intent, String resolvedType,
              int flags, int user) {
            this.type=type;this.packageName=name;this.requestCode=requestCode;
            this.intent=new Intent(intent);this.resolvedType=resolvedType;
            this.flags=flags;this.user=user;
        }
        boolean matches(Token other) {
            return type==other.type && requestCode==other.requestCode && flags==other.flags
                && user==other.user && packageName.equals(other.packageName)
                && Objects.equals(resolvedType,other.resolvedType)
                && intent.filterEquals(other.intent);
        }
        private SdPendingIntents registry() { return SdPendingIntents.this; }
        @Override public void send(int code, Intent fill, String type, IBinder whitelist,
                                   IIntentReceiver finished, String permission, Bundle options) {
            try { dispatch(this,code,fill,type,whitelist,finished,permission,options); }
            catch(RuntimeException failure) { throw failure; }
            catch(Exception failure) { throw new IllegalStateException("PendingIntent delivery failed",failure); }
        }
        @Override public boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            if (code != SIP_IDENTITY) return super.onTransact(code, data, reply, flags);
            if (Binder.getCallingUid() != Process.myUid()) throw new SecurityException("PendingIntent identity UID differs");
            data.enforceInterface(SIP_IDENTITY_DESCRIPTOR);
            synchronized (SdPendingIntents.this) {
                reply.writeNoException();
                reply.writeString(packageName);
                reply.writeInt(Process.myUid());
                reply.writeInt(canceled ? 1 : 0);
            }
            return true;
        }
    }

    /** Verify the actual token even when the SIP account belongs to another process. */
    static void requireSipOwner(PendingIntent intent, String packageName) throws RemoteException {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(SIP_IDENTITY_DESCRIPTOR);
            if (!intent.getTarget().asBinder().transact(SIP_IDENTITY, data, reply, 0)) {
                throw new SecurityException("SIP PendingIntent identity unavailable");
            }
            reply.readException();
            if (!packageName.equals(reply.readString()) || reply.readInt() != Process.myUid() || reply.readInt() != 0) {
                throw new SecurityException("SIP PendingIntent owner differs or token was canceled");
            }
        } finally { data.recycle(); reply.recycle(); }
    }

    static void sendSip(PendingIntent intent, String packageName, Intent fill) throws RemoteException {
        requireSipOwner(intent, packageName);
        intent.getTarget().send(101, fill, null, null, null, null, null);
    }

    private void ownPackage(String name) {
        if(!SdApkPackage.NAME.equals(name))throw new SecurityException("PendingIntent creator differs");
    }
    private static boolean allowedTargetPackage(String target) {
        if (target == null || SdApkPackage.NAME.equals(target)) return true;
        return SdGmsPolicy.isGmsPackage(target) || SdIntentRegistry.packageSnapshot(target) != null;
    }
    private void ownIntent(Intent intent) {
        if(intent==null)throw new IllegalArgumentException("PendingIntent Intent required");
        if(intent.hasFileDescriptors())throw new IllegalArgumentException("Intent contains file descriptors");
        if(intent.getPackage()!=null&&!allowedTargetPackage(intent.getPackage()))
            throw new SecurityException("Cross-application PendingIntent unavailable");
        if(intent.getComponent()!=null&&!allowedTargetPackage(intent.getComponent().getPackageName()))
            throw new SecurityException("Cross-application PendingIntent component unavailable");
        if(intent.getSelector()!=null)ownIntent(intent.getSelector());
    }
    private static void noOptions(Bundle options) {
        if(options!=null&&!options.isEmpty())throw new UnsupportedOperationException("PendingIntent launch options unavailable");
    }
    synchronized IIntentSender create(Object[] args) {
        int type=(Integer)args[0],request=(Integer)args[4],flags=(Integer)args[7],user=(Integer)args[9];
        String name=(String)args[1];ownPackage(name);
        if(user!=Process.myUid()/100000)throw new SecurityException("PendingIntent user differs");
        if(args[2]!=null||args[3]!=null)throw new UnsupportedOperationException("Activity-result PendingIntent unavailable");
        if(type!=ActivityManager.INTENT_SENDER_BROADCAST&&type!=ActivityManager.INTENT_SENDER_ACTIVITY
                &&type!=ActivityManager.INTENT_SENDER_SERVICE&&type!=ActivityManager.INTENT_SENDER_FOREGROUND_SERVICE)
            throw new UnsupportedOperationException("PendingIntent operation unavailable: "+type);
        Intent[] intents=(Intent[])args[5];String[] types=(String[])args[6];
        if(intents==null||intents.length!=1)throw new UnsupportedOperationException("PendingIntent requires one Intent; task-stack launch unavailable");
        if(types!=null&&types.length!=1)throw new IllegalArgumentException("Resolved type count differs");
        ownIntent(intents[0]);noOptions((Bundle)args[8]);
        boolean noCreate=(flags&PendingIntent.FLAG_NO_CREATE)!=0;
        boolean cancel=(flags&PendingIntent.FLAG_CANCEL_CURRENT)!=0;
        boolean update=(flags&PendingIntent.FLAG_UPDATE_CURRENT)!=0;
        flags&=~(PendingIntent.FLAG_NO_CREATE|PendingIntent.FLAG_CANCEL_CURRENT|PendingIntent.FLAG_UPDATE_CURRENT);
        Token key=new Token(type,name,request,intents[0],types==null?null:types[0],flags,user);
        Token previous=null;
        for(Token token:active)if(token.matches(key)){previous=token;break;}
        if(previous!=null) {
            if(!cancel) {
                if(update)previous.intent.replaceExtras(intents[0]);
                System.err.println("SDPENDINGINTENT=reused|type="+type+"|updated="+update);
                return previous;
            }
            cancel(previous);
        }
        if(noCreate)return previous;
        if(active.size()>=4096)throw new IllegalStateException("Application PendingIntent limit reached");
        active.add(key);System.err.println("SDPENDINGINTENT=created|type="+type+"|scope=application-process|active="+active.size());
        return key;
    }
    private Token find(IIntentSender sender) {
        if(sender==null)return null;
        IBinder binder=sender.asBinder();
        if(!(binder instanceof SdPendingIntents.Token))return null;
        Token token=(Token)binder;
        // An inner token can only dispatch through its original registry.
        return token.registry()==this?token:null;
    }
    private synchronized void cancel(Token token) {
        if(token.canceled)return;
        token.canceled=true;active.remove(token);
        final ArrayList<IResultReceiver> callbacks=new ArrayList<IResultReceiver>(token.listeners);
        token.listeners.clear();
        if(!callbacks.isEmpty())new android.os.Handler(android.os.Looper.getMainLooper()).post(new Runnable(){
            public void run(){for(IResultReceiver receiver:callbacks)try{receiver.send(android.app.Activity.RESULT_CANCELED,null);}catch(RemoteException gone){}}
        });
        System.err.println("SDPENDINGINTENT=canceled|type="+token.type+"|active="+active.size());
    }
    private int dispatch(Token token,int code,Intent fill,String type,IBinder whitelist,
                         IIntentReceiver finished,String permission,Bundle options)throws Exception {
        Intent selected;String selectedType;
        synchronized(this) {
            if(token.canceled)return ActivityManager.START_CANCELED;
            if(whitelist!=null)throw new UnsupportedOperationException("PendingIntent whitelist unavailable");
            noOptions(options);
            if(finished!=null&&token.type==ActivityManager.INTENT_SENDER_BROADCAST)
                throw new UnsupportedOperationException("Ordered PendingIntent completion callback unavailable");
            selected=new Intent(token.intent);selectedType=token.resolvedType;
            if((token.flags&PendingIntent.FLAG_IMMUTABLE)==0&&fill!=null) {
                int changes=selected.fillIn(fill,token.flags);
                if((changes&Intent.FILL_IN_DATA)!=0)selectedType=type;
            }
            ownIntent(selected);
            if((token.flags&PendingIntent.FLAG_ONE_SHOT)!=0)cancel(token);
        }
        if(token.type==ActivityManager.INTENT_SENDER_BROADCAST) {
            owner.dispatchPendingBroadcast(selected,selectedType,code,permission,token.user);
        } else if(token.type==ActivityManager.INTENT_SENDER_ACTIVITY) {
            if(permission!=null)throw new UnsupportedOperationException("Activity PendingIntent receiver permission unavailable");
            SdActivityHost.requestStart(selected,null,null,-1);
        } else {
            if(permission!=null)throw new UnsupportedOperationException("Service PendingIntent receiver permission unavailable");
            boolean foreground=token.type==ActivityManager.INTENT_SENDER_FOREGROUND_SERVICE;
            if(SdKernelServices.enabled()&&SdRemoteServices.isRemote(selected,selectedType))
                SdRemoteServices.start(selected,selectedType,foreground,token.packageName,token.user);
            else SdServiceHost.start(selected,selectedType,foreground,token.packageName,token.user);
        }
        if(finished!=null)finished.performReceive(new Intent(selected),0,null,null,false,false,token.user);
        System.err.println("SDPENDINGINTENT=sent|type="+token.type+"|delivery=existing-application-backend");
        return ActivityManager.START_SUCCESS;
    }
    Object invoke(String name,Object[] args)throws Exception {
        if(name.equals("getIntentSender"))return create(args);
        Token token=find((IIntentSender)args[0]);
        if(name.equals("cancelIntentSender")){if(token!=null)cancel(token);return null;}
        if(name.equals("sendIntentSender")) {
            if(token==null)return ActivityManager.START_CANCELED;
            return dispatch(token,(Integer)args[2],(Intent)args[3],(String)args[4],(IBinder)args[1],(IIntentReceiver)args[5],(String)args[6],(Bundle)args[7]);
        }
        if(name.equals("getPackageForIntentSender"))return token==null?null:token.packageName;
        if(name.equals("getUidForIntentSender"))return token==null?-1:Process.myUid();
        if(name.equals("getIntentForIntentSender"))return token==null?null:new Intent(token.intent);
        if(name.equals("isIntentSenderAnActivity"))return token!=null&&token.type==ActivityManager.INTENT_SENDER_ACTIVITY;
        if(name.equals("isIntentSenderAForegroundService"))return token!=null&&token.type==ActivityManager.INTENT_SENDER_FOREGROUND_SERVICE;
        if(name.equals("isIntentSenderABroadcast"))return token!=null&&token.type==ActivityManager.INTENT_SENDER_BROADCAST;
        if(name.equals("isIntentSenderTargetedToPackage"))return token!=null&&(token.intent.getPackage()!=null||token.intent.getComponent()!=null);
        if(name.equals("getTagForIntentSender"))return token==null?null:(args[1]==null?"":args[1])+"saildroid:"+token.type+":"+token.requestCode;
        if(name.equals("registerIntentSenderCancelListener")||name.equals("unregisterIntentSenderCancelListener")) {
            if(token==null)throw new IllegalArgumentException("Unknown PendingIntent token");
            IResultReceiver listener=(IResultReceiver)args[1];
            if(listener==null)throw new IllegalArgumentException("Cancel listener required");
            boolean notify=false;
            synchronized(this){if(name.startsWith("unregister"))token.listeners.remove(listener);else if(token.canceled)notify=true;else if(!token.listeners.contains(listener))token.listeners.add(listener);}
            if(notify)listener.send(android.app.Activity.RESULT_CANCELED,null);
            return null;
        }
        throw new UnsupportedOperationException("PendingIntent method unavailable: "+name);
    }
}
