package org.saildroid.manager;

import android.content.Intent;
import android.content.pm.PackageParser;
import android.content.pm.Signature;
import android.content.res.AssetManager;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;
import android.util.Base64;
import org.json.JSONArray;
import org.json.JSONObject;
import java.io.*;
import java.nio.channels.*;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.TimeUnit;
import java.util.zip.*;

/** Signed APK installation and reversible updates in the ordinary user's store. */
public final class SdAppRegistry {
    public static final class ProgressInfo {
        public final String stage;
        public final String detail;
        public final String meta;
        public final int percent;
        public final boolean indeterminate;
        public final long elapsedMs;

        public ProgressInfo(String stage, String detail, String meta,
                            int percent, boolean indeterminate, long elapsedMs) {
            this.stage = stage == null ? "" : stage;
            this.detail = detail == null ? "" : detail;
            this.meta = meta == null ? "" : meta;
            this.percent = Math.max(0, Math.min(100, percent));
            this.indeterminate = indeterminate;
            this.elapsedMs = Math.max(0L, elapsedMs);
        }
    }

    public interface Progress {
        void update(String message);
        default void update(ProgressInfo info) {
            if (info != null) update(info.detail);
        }
    }

    static void emitProgress(Progress progress, String stage, String detail, String meta,
                             int percent, boolean indeterminate, long elapsedMs) {
        if (progress == null) return;
        progress.update(new ProgressInfo(stage, detail, meta, percent, indeterminate, elapsedMs));
    }

    static Progress scaledProgress(final Progress delegate, final int startPct, final int endPct,
                                   final long overallStartNs, final String detailPrefix) {
        if (delegate == null) return null;
        return new Progress() {
            @Override
            public void update(String message) {
                long elapsed = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - overallStartNs);
                String text = (detailPrefix != null && !detailPrefix.isEmpty()) ? (detailPrefix + message) : message;
                delegate.update(new ProgressInfo("aot", text, "", startPct, false, elapsed));
            }

            @Override
            public void update(ProgressInfo info) {
                if (info == null) return;
                int mapped = startPct + (int) Math.round((endPct - startPct) * (info.percent / 100.0));
                mapped = Math.max(startPct, Math.min(endPct, mapped));
                long elapsed = info.elapsedMs > 0
                        ? info.elapsedMs
                        : TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - overallStartNs);
                String text = (detailPrefix != null && !detailPrefix.isEmpty())
                        ? (detailPrefix + info.detail)
                        : info.detail;
                delegate.update(new ProgressInfo(info.stage, text, info.meta, mapped, info.indeterminate, elapsed));
            }
        };
    }

    static String formatElapsed(long elapsedMs) {
        long secs = Math.max(0L, elapsedMs / 1000L);
        return String.format(Locale.US, "%02d:%02d", secs / 60L, secs % 60L);
    }

    private static void copyWithProgress(InputStream in, File target, long totalBytes,
                                         Progress progress, int startPct, int endPct, long startNs) throws IOException {
        try (OutputStream out = new FileOutputStream(target)) {
            byte[] block = new byte[65536];
            long copied = 0;
            long lastEmitNs = 0;
            int lastPct = -1;
            int n;
            while ((n = in.read(block)) > 0) {
                out.write(block, 0, n);
                copied += n;
                if (progress != null && totalBytes > 0) {
                    long now = System.nanoTime();
                    int pct = startPct + (int) Math.round((endPct - startPct) * Math.min(1.0, (double) copied / (double) totalBytes));
                    if (pct != lastPct && (pct - lastPct >= 2 || now - lastEmitNs >= 200_000_000L || copied >= totalBytes)) {
                        lastPct = pct;
                        lastEmitNs = now;
                        long elapsed = TimeUnit.NANOSECONDS.toMillis(now - startNs);
                        String meta = String.format(Locale.US, "%.1f / %.1f MB · 已耗时 %s",
                                copied / (1024.0 * 1024.0), totalBytes / (1024.0 * 1024.0), formatElapsed(elapsed));
                        emitProgress(progress, "copy", "正在复制安装包…", meta, pct, false, elapsed);
                    }
                }
            }
        }
    }

    private static void cleanupOldVersions(File versionsDir, File keepDir) {
        if (versionsDir == null || !versionsDir.isDirectory() || keepDir == null) return;
        File[] children = versionsDir.listFiles();
        if (children == null) return;
        String keepName = keepDir.getName();
        for (File child : children) {
            if (keepName.equals(child.getName())) continue;
            try {
                deleteTree(child);
            } catch (IOException ignored) {
                System.err.println("APP_REGISTRY=old_version_cleanup_failed|dir=" + child.getName());
            }
        }
    }
    private static final File APPS=new File(System.getProperty("saidroid.apps.directory","/home/art/apps"));
    private static final File DESKTOP=new File(System.getProperty("saidroid.desktop.directory",new File(System.getenv("HOME"),".local/share/applications").getAbsolutePath()));
    static final String STABLE_LAUNCHER="/home/art/current/libexec/saildroid-app";
    public static boolean validName(String name){return name!=null&&name.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+")&&!name.equals("android")&&!name.startsWith("org.saildroid.");}
    private static void directory(File file)throws IOException{if(!file.isDirectory()&&!file.mkdirs())throw new IOException("无法创建应用目录");}
    private static File child(File parent,String name)throws IOException{File file=new File(parent,name);if(!new File(parent.getCanonicalFile(),name).getAbsolutePath().equals(file.getCanonicalPath()))throw new IOException("应用目录包含无效链接");return file;}
    private static File app(String name)throws IOException{if(!validName(name))throw new IllegalArgumentException("无效的软件包名称");return child(APPS,name);}
    private static byte[] bytes(File file)throws IOException{try(InputStream in=new FileInputStream(file);ByteArrayOutputStream out=new ByteArrayOutputStream()){byte[] data=new byte[65536];int n;while((n=in.read(data))>0)out.write(data,0,n);return out.toByteArray();}}
    private static JSONObject read(File file)throws Exception{return new JSONObject(new String(bytes(file),"UTF-8"));}
    private static void atomic(File file,byte[] value)throws IOException{atomic(file,value,false);}
    private static void atomic(File file,byte[] value,boolean executable)throws IOException{
        directory(file.getParentFile());File temp=File.createTempFile(".saidroid-",".tmp",file.getParentFile());boolean saved=false;
        try{try(FileOutputStream out=new FileOutputStream(temp)){out.write(value);out.getFD().sync();}temp.setReadable(true,false);if(executable&&!temp.setExecutable(true,false))throw new IOException("无法启用应用启动入口");if(!temp.renameTo(file))throw new IOException("无法保存安装记录");saved=true;}finally{if(!saved)temp.delete();}
    }
    private static void write(File file,JSONObject value)throws Exception{atomic(file,value.toString(2).getBytes("UTF-8"));}
    static String hex(byte[] bytes){StringBuilder out=new StringBuilder();for(byte value:bytes)out.append(String.format(Locale.US,"%02x",value&255));return out.toString();}
    static String sha(File file)throws Exception{MessageDigest digest=MessageDigest.getInstance("SHA-256");try(InputStream in=new FileInputStream(file)){byte[] block=new byte[65536];int n;while((n=in.read(block))>0)digest.update(block,0,n);}return hex(digest.digest());}
    private static void copy(InputStream in,File target)throws IOException{try(OutputStream out=new FileOutputStream(target)){byte[] block=new byte[65536];int n;while((n=in.read(block))>0)out.write(block,0,n);}}
    private static List<String> signers(Signature[] signatures)throws Exception{ArrayList<String> result=new ArrayList<String>();if(signatures!=null)for(Signature signature:signatures)result.add(hex(MessageDigest.getInstance("SHA-256").digest(signature.toByteArray())));Collections.sort(result);return result;}
    public static JSONObject get(String name)throws Exception{JSONObject value=read(child(app(name),"record.json"));if(!name.equals(value.getString("package")))throw new IOException("安装记录不匹配");return value;}
    public static List<JSONObject> installed(){ArrayList<JSONObject> result=new ArrayList<JSONObject>();File[] dirs=APPS.listFiles();if(dirs!=null)for(File dir:dirs)if(validName(dir.getName()))try{result.add(get(dir.getName()));}catch(Exception ignored){System.err.println("APP_REGISTRY=invalid_record|package="+dir.getName());}return result;}
    private static final class StopLock implements Closeable {
        final RandomAccessFile file;final FileLock lock;
        StopLock(String name)throws IOException{if(!Boolean.getBoolean("saidroid.cli.offline")){try{String rawState=NativeHost.state(name);if(rawState!=null&&!rawState.isEmpty()&&new JSONObject(rawState).optBoolean("running"))throw new IOException("请先关闭应用，再更新、重编 AOT 或卸载。");}catch(IOException failure){throw failure;}catch(Exception failure){throw new IOException("应用状态不可用",failure);}}File runtime=new File(System.getProperty("saidroid.runtime.directory","/run/user/"+android.os.Process.myUid()+"/saildroid"));directory(runtime);file=new RandomAccessFile(new File(runtime,name+".lock"),"rw");FileLock held;
            try{held=file.getChannel().tryLock();}catch(OverlappingFileLockException busy){held=null;}
            if(held==null){file.close();throw new IOException("请先关闭应用，再更新或卸载。");}lock=held;}
        public void close()throws IOException{lock.release();file.close();}
    }
    public static boolean isSplitBundleName(String name){
        if(name==null)return false;
        String lower=name.toLowerCase(Locale.US);
        return lower.endsWith(".apks")||lower.endsWith(".xapk")||lower.endsWith(".apkm");
    }
    public static boolean isInstallableFileName(String name){
        if(name==null)return false;
        String lower=name.toLowerCase(Locale.US);
        return lower.endsWith(".apk")||isSplitBundleName(lower);
    }
    private static boolean isForeignAbiSplit(String splitName){
        if(splitName==null)return false;
        String lower=splitName.toLowerCase(Locale.US);
        if(lower.contains("arm64")||lower.contains("aarch64"))return false;
        return lower.contains("armeabi")||lower.contains("x86")||lower.contains("mips")||lower.endsWith(".v7a")||lower.endsWith("_v7a");
    }
    private static boolean hasZipMagic(File f){
        if(f==null||!f.isFile()||f.length()<64)return false;
        try(InputStream in=new FileInputStream(f)){
            byte[] m=new byte[4];
            return in.read(m)==4&&m[0]==0x50&&m[1]==0x4b&&m[2]==0x03&&m[3]==0x04;
        }catch(IOException ignored){return false;}
    }
    private static String safeSplitFileName(String splitName,int idx){
        String raw=(splitName==null||splitName.isEmpty())?("part"+idx):splitName;
        String cleaned=raw.replaceAll("[^A-Za-z0-9._-]","_");
        if(cleaned.startsWith(".")||cleaned.contains(".."))cleaned="part"+idx;
        return "split_"+cleaned+".apk";
    }
    public static synchronized JSONObject install(File source,Progress progress)throws Exception{
        if(source==null||(!source.isFile()&&!source.isDirectory()))throw new IOException("找不到 APK 文件");
        if(source.isFile()&&source.length()==0)throw new IOException("找不到 APK 文件");
        directory(APPS);
        long startNs=System.nanoTime();
        File stage=child(APPS,".install-"+android.os.Process.myPid()+"-"+System.nanoTime());if(!stage.mkdir())throw new IOException("无法创建安装目录");
        try{
            ArrayList<File> stagedApks=new ArrayList<File>();
            ArrayList<String> stagedSplitNames=new ArrayList<String>();
            ArrayList<File> stagedSplitFiles=new ArrayList<File>();
            File apk=new File(stage,"base.apk");
            boolean isMulti=source.isDirectory()||isSplitBundleName(source.getName());
            if(!isMulti){
                emitProgress(progress,"copy","正在读取安装包…",String.format(Locale.US,"%.1f MB",source.length()/(1024.0*1024.0)),2,false,0);
                try(InputStream in=new FileInputStream(source)){copyWithProgress(in,apk,source.length(),progress,2,12,startNs);}
                stagedApks.add(apk);
            }else{
                emitProgress(progress,"copy","正在解包多 APK / Split 安装包…",source.getName(),2,false,0);
                File rawDir=new File(stage,".raw-splits");if(!rawDir.mkdir())throw new IOException("无法创建分包临时目录");
                ArrayList<File> candidates=new ArrayList<File>();
                if(source.isDirectory()){
                    File[] listed=source.listFiles();
                    if(listed!=null){
                        Arrays.sort(listed,new Comparator<File>(){public int compare(File a,File b){return a.getName().compareTo(b.getName());}});
                        for(File f:listed){
                            if(!Files.isSymbolicLink(f.toPath())&&hasZipMagic(f)){
                                File copied=new File(rawDir,"cand_"+candidates.size()+".apk");
                                try(InputStream in=new FileInputStream(f)){copy(in,copied);}
                                candidates.add(copied);
                            }
                        }
                    }
                }else{
                    try(ZipFile bundle=new ZipFile(source)){
                        Enumeration<? extends ZipEntry> entries=bundle.entries();
                        while(entries.hasMoreElements()){
                            ZipEntry entry=entries.nextElement();
                            if(entry.isDirectory())continue;
                            String en=entry.getName();
                            if(!en.toLowerCase(Locale.US).endsWith(".apk"))continue;
                            if(en.contains(".."))continue;
                            File extracted=new File(rawDir,"cand_"+candidates.size()+".apk");
                            try(InputStream in=bundle.getInputStream(entry)){copy(in,extracted);}
                            if(hasZipMagic(extracted))candidates.add(extracted);
                            else extracted.delete();
                        }
                    }
                }
                if(candidates.isEmpty())throw new IOException("分包中未找到有效 APK 文件");
                emitProgress(progress,"copy","正在筛选 arm64 分包…",candidates.size()+" 个分包",10,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
                File baseCandidate=null;String expectedPkg=null;
                boolean sawAbiSplit=false,sawArm64Split=false;
                ArrayList<File> splitCandidates=new ArrayList<File>();
                ArrayList<String> splitCandidateNames=new ArrayList<String>();
                HashSet<String> seenSplitNames=new HashSet<String>();
                for(File cand:candidates){
                    PackageParser.ApkLite lite=PackageParser.parseApkLite(cand,0);
                    if(expectedPkg==null)expectedPkg=lite.packageName;
                    else if(!expectedPkg.equals(lite.packageName))throw new SecurityException("分包中包含不匹配的软件包名: "+lite.packageName);
                    if(lite.splitName==null||lite.splitName.isEmpty()){
                        if(baseCandidate!=null)throw new IOException("分包中包含多个 base APK");
                        baseCandidate=cand;
                    }else{
                        String sn=lite.splitName;
                        String sl=sn.toLowerCase(Locale.US);
                        if(sl.contains("arm64")||sl.contains("aarch64")){sawAbiSplit=true;sawArm64Split=true;}
                        else if(isForeignAbiSplit(sn)){sawAbiSplit=true;continue;}
                        if(!seenSplitNames.add(sn))throw new SecurityException("分包中包含重复的 splitName: "+sn);
                        splitCandidates.add(cand);
                        splitCandidateNames.add(sn);
                    }
                }
                if(baseCandidate==null)throw new IOException("分包中缺少基础 base.apk");
                if(sawAbiSplit&&!sawArm64Split)throw new IllegalArgumentException("此 Split 安装包不包含 arm64-v8a 组件");
                if(!baseCandidate.renameTo(apk))throw new IOException("无法暂存 base.apk");
                stagedApks.add(apk);
                for(int i=0;i<splitCandidates.size();i++){
                    File destSplit=new File(stage,safeSplitFileName(splitCandidateNames.get(i),i));
                    if(!splitCandidates.get(i).renameTo(destSplit))throw new IOException("无法暂存分包 "+splitCandidateNames.get(i));
                    stagedApks.add(destSplit);
                    stagedSplitFiles.add(destSplit);
                    stagedSplitNames.add(splitCandidateNames.get(i));
                }
                deleteTree(rawDir);
            }
            emitProgress(progress,"parse","正在解析安装包清单…","",14,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
            PackageParser parser=new PackageParser();
            PackageParser.Package metadata=parser.parsePackage(stagedSplitFiles.isEmpty()?apk:stage,0);
            if(!validName(metadata.packageName))throw new SecurityException("此软件包名称不能安装");
            emitProgress(progress,"verify","正在验证安装包签名…",metadata.packageName,17,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
            PackageParser.collectCertificates(metadata,false);
            Signature[] signatures=metadata.mSigningDetails.signatures;List<String> identities=signers(signatures);if(identities.isEmpty())throw new SecurityException("安装包没有有效签名");
            try(StopLock stopped=new StopLock(metadata.packageName)){
                File app=app(metadata.packageName),recordFile=child(app,"record.json");byte[] previous=recordFile.isFile()?bytes(recordFile):null;
                if(previous!=null){JSONArray saved=new JSONObject(new String(previous,"UTF-8")).getJSONArray("signers");ArrayList<String> old=new ArrayList<String>();for(int i=0;i<saved.length();i++)old.add(saved.getString(i));Collections.sort(old);if(!old.equals(identities))throw new SecurityException("此更新的签名与已安装应用不同");}
                emitProgress(progress,"extract","正在提取 arm64 原生组件…",metadata.packageName,22,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
                File libraries=new File(stage,"lib");directory(libraries);boolean nativeCode=false,arm64=false;HashSet<String> names=new HashSet<String>();
                int extractedSoCount=0;
                for(File srcApk:stagedApks){
                    try(ZipFile zip=new ZipFile(srcApk)){
                        ArrayList<ZipEntry> arm64Entries=new ArrayList<ZipEntry>();
                        Enumeration<? extends ZipEntry> entries=zip.entries();
                        while(entries.hasMoreElements()){
                            ZipEntry entry=entries.nextElement();String name=entry.getName();
                            if(name.startsWith("lib/")&&name.endsWith(".so")&&!entry.isDirectory())nativeCode=true;
                            if(name.startsWith("lib/arm64-v8a/")&&!entry.isDirectory())arm64Entries.add(entry);
                        }
                        int totalLibs=arm64Entries.size();
                        for(int i=0;i<totalLibs;i++){
                            ZipEntry entry=arm64Entries.get(i);String name=entry.getName();
                            String basename=name.substring(14);if(!basename.matches("[A-Za-z0-9_+$.-]+\\.so(?:\\.[0-9]+)*")||basename.contains("..")||basename.contains("_bio.so")||!names.add(basename))throw new SecurityException("安装包包含无效或重复的组件路径");
                            File destination=new File(libraries,basename);try(InputStream in=zip.getInputStream(entry)){copy(in,destination);}
                            arm64=true;extractedSoCount++;
                            int pct=22+(int)Math.round(14.0*(i+1)/Math.max(1,totalLibs));
                            emitProgress(progress,"extract","正在提取 arm64 原生组件…",basename+" ("+extractedSoCount+")",pct,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
                        }
                    }
                }
                if(nativeCode&&!arm64)throw new IllegalArgumentException("此安装包没有 arm64 组件，请选择 arm64-v8a 或纯 Java 安装包");
                emitProgress(progress,"resources","正在提取应用图标与元数据…",metadata.packageName,38,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
                String launcher=null;for(PackageParser.Activity activity:metadata.activities)if(activity.info.enabled)for(PackageParser.ActivityIntentInfo filter:activity.intents)if(filter.hasAction(Intent.ACTION_MAIN)&&filter.hasCategory(Intent.CATEGORY_LAUNCHER)){launcher=activity.info.name;break;}
                String label=metadata.applicationInfo.nonLocalizedLabel==null?metadata.packageName:metadata.applicationInfo.nonLocalizedLabel.toString();
                AssetManager assets=new AssetManager();
                try{
                    if(assets.addAssetPath(apk.getAbsolutePath())==0)throw new IOException("无法读取应用资源");
                    for(File sp:stagedSplitFiles){assets.addAssetPath(sp.getAbsolutePath());}
                    Resources sys=Resources.getSystem();
                    Resources resources=new Resources(assets,sys.getDisplayMetrics(),sys.getConfiguration());
                    if(metadata.applicationInfo.labelRes!=0)label=resources.getText(metadata.applicationInfo.labelRes).toString();
                    Drawable icon;try{icon=resources.getDrawable(metadata.applicationInfo.icon);}catch(Exception missing){icon=sys.getDrawable(android.R.drawable.sym_def_app_icon);}
                    Bitmap bitmap=Bitmap.createBitmap(128,128,Bitmap.Config.ARGB_8888);
                    Canvas canvas=new Canvas(bitmap);
                    icon.setBounds(0,0,128,128);icon.draw(canvas);
                    canvas.setBitmap(null);
                    try(OutputStream out=new FileOutputStream(new File(stage,"icon.png"))){if(!bitmap.compress(Bitmap.CompressFormat.PNG,100,out))throw new IOException("无法保存应用图标");}
                    bitmap.recycle();
                    icon=null;resources=null;
                }finally{
                    // Avoid racing AssetManager.close() with FinalizerDaemon's ApkAssets.finalize()
                    // on rapid multi-APK installations; let GC finalize native AssetManager cleanly.
                    assets=null;
                }
                JSONObject record=new JSONObject();record.put("package",metadata.packageName);record.put("debuggable",(metadata.applicationInfo.flags&android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE)!=0);record.put("label",label);record.put("versionName",metadata.mVersionName);record.put("versionCode",metadata.mVersionCode);record.put("apkSha256",sha(apk));record.put("signers",new JSONArray(identities));record.put("launchActivity",launcher==null?JSONObject.NULL:launcher);
                JSONArray certificates=new JSONArray();for(Signature signature:signatures)certificates.put(Base64.encodeToString(signature.toByteArray(),Base64.NO_WRAP));record.put("certificates",certificates);
                // Perf #7: persist requested/declared permissions so Manager dashboard avoids reopening APK AssetManager.
                JSONArray reqPerms=new JSONArray();
                if(metadata.requestedPermissions!=null){for(String p:metadata.requestedPermissions)if(p!=null&&!p.isEmpty())reqPerms.put(p);}
                record.put("requestedPermissions",reqPerms);
                JSONArray declPerms=new JSONArray();
                if(metadata.permissions!=null){for(PackageParser.Permission p:metadata.permissions)if(p!=null&&p.info!=null&&p.info.name!=null&&!p.info.name.isEmpty())declPerms.put(p.info.name);}
                record.put("declaredPermissions",declPerms);
                JSONArray splitShas=new JSONArray();
                for(File sp:stagedSplitFiles)splitShas.put(sha(sp));
                directory(app);File versions=child(app,"versions");directory(versions);File destination=child(versions,record.getString("apkSha256")+"-"+Long.toHexString(System.nanoTime()));
                if(destination.exists()||!stage.renameTo(destination))throw new IOException("无法保存安装包");File data=child(app,"data");directory(data);
                record.put("apk",new File(destination,"base.apk").getAbsolutePath());record.put("native",new File(destination,"lib").getAbsolutePath());record.put("icon",new File(destination,"icon.png").getAbsolutePath());record.put("data",data.getAbsolutePath());
                if(!stagedSplitFiles.isEmpty()){
                    JSONArray splitNamesArr=new JSONArray();
                    JSONArray splitApksArr=new JSONArray();
                    for(int i=0;i<stagedSplitFiles.size();i++){
                        splitNamesArr.put(stagedSplitNames.get(i));
                        splitApksArr.put(new File(destination,stagedSplitFiles.get(i).getName()).getAbsolutePath());
                    }
                    record.put("splitNames",splitNamesArr);
                    record.put("splitApks",splitApksArr);
                    record.put("splitSha256s",splitShas);
                }
                emitProgress(progress,"aot","正在准备运行环境…",label,42,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
                record.put("installAot",InstallAot.build(metadata,destination,record,scaledProgress(progress,42,92,startNs,"")));
                emitProgress(progress,"publish","正在注册应用与桌面启动入口…",label,94,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
                try{write(recordFile,record);writeDesktop(record);}catch(Exception failure){if(previous==null)recordFile.delete();else atomic(recordFile,previous);throw failure;}
                // P1-17: reclaim obsolete version directories after atomic commit.
                cleanupOldVersions(versions,destination);
                try{Class.forName("SdIntentRegistry").getMethod("indexPackage",PackageParser.Package.class,String.class,String.class).invoke(null,metadata,label,record.getString("apk"));}catch(Throwable ignored){}
                try{
                    boolean replacing=previous!=null;
                    org.saildroid.host.HostApi.notifyPackageChanged(metadata.packageName,Intent.ACTION_PACKAGE_ADDED,replacing);
                    if(replacing){org.saildroid.host.HostApi.notifyPackageChanged(metadata.packageName,Intent.ACTION_PACKAGE_REPLACED,true);}
                }catch(Throwable ignored){}
                emitProgress(progress,"done","安装完成",label+" · 总耗时 "+formatElapsed(TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs)),100,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
                return record;
            }
        }finally{if(stage.exists()||Files.isSymbolicLink(stage.toPath()))deleteTree(stage);}
    }
    private static String desktopText(String value){return value.replace("\\","\\\\").replace("\n","\\n").replace("\r","\\r");}
    public static String desktopId(String name)throws Exception{
        byte[] hash=java.security.MessageDigest.getInstance("SHA-256").digest(name.getBytes("UTF-8"));StringBuilder key=new StringBuilder("org.saildroid.app.p");for(int i=0;i<10;i++)key.append(String.format(java.util.Locale.US,"%02x",hash[i]&255));return key.toString();
    }
    private static File legacyActivationFile(String name)throws Exception{
        File services=new File(System.getenv("HOME"),".local/share/dbus-1/services");return new File(services,desktopId(name)+".service");
    }
    private static void writeDesktop(JSONObject record)throws Exception{
        directory(DESKTOP);String name=record.getString("package");File desktop=new File(DESKTOP,desktopId(name)+".desktop");File legacy=new File(DESKTOP,"saildroid-"+name+".desktop");if(record.isNull("launchActivity")){if(desktop.exists()&&!desktop.delete())throw new IOException("无法移除无启动入口的图标");if(legacy.exists()&&!legacy.delete())throw new IOException("无法移除旧启动入口");File activation=legacyActivationFile(name);if(activation.exists()&&!activation.delete())throw new IOException("无法移除旧启动入口");return;}
        // Sailfish can match another app's window against this shared launcher.
        // Dispatch every activation to the package-aware host manager without a second launch card.
        // Launch through the stable active-runtime link. A versioned release
        // path breaks every icon after a runtime switch: the old release's
        // host is rejected by the active session manager.
        String launcher=STABLE_LAUNCHER;
        String service=desktopId(name);File oldActivation=legacyActivationFile(name);if(oldActivation.exists()&&!oldActivation.delete())throw new IOException("无法清理旧启动入口");
        String text="[Desktop Entry]\nType=Application\nName="+desktopText(record.getString("label"))+"\nExec="+launcher+" --package "+name+" --desktop-token "+name+"\nIcon="+record.getString("icon")+"\nStartupNotify=false\nX-apkd-packageName="+service+"\nX-Sailfish-ApplicationType=generic\n\n[X-Sailjail]\nSandboxing=Disabled\nOrganizationName=org.saildroid.app\nApplicationName="+service.substring("org.saildroid.app.".length())+"\n";
        byte[] desired=text.getBytes("UTF-8");
        boolean unchanged=false;
        if(desktop.isFile()&&desktop.length()==desired.length){try{unchanged=Arrays.equals(bytes(desktop),desired);}catch(IOException ignored){}}
        if(!unchanged)atomic(desktop,desired);
        if(legacy.exists()&&!legacy.delete())throw new IOException("无法移除旧启动入口");
    }
    public static synchronized void refreshLaunchers()throws Exception{for(JSONObject record:installed())writeDesktop(record);}
    public static synchronized void uninstall(String name)throws Exception{get(name);try(StopLock stopped=new StopLock(name)){File entry=new File(DESKTOP,desktopId(name)+".desktop");File legacy=new File(DESKTOP,"saildroid-"+name+".desktop");if(entry.exists()&&!entry.delete())throw new IOException("无法移除启动图标");if(legacy.exists()&&!legacy.delete())throw new IOException("无法移除旧启动入口");File activation=legacyActivationFile(name);if(activation.exists()&&!activation.delete())throw new IOException("无法移除启动入口");try{ContainerBridge.uninstall("api33",name);}catch(Throwable ignored){}try{ContainerBridge.uninstall("api35",name);}catch(Throwable ignored){}deleteTree(app(name));try{AppPermissionManager.clearPermissions(name);}catch(Throwable ignored){}try{Class.forName("SdIntentRegistry").getMethod("removePackage",String.class).invoke(null,name);}catch(Throwable ignored){}try{org.saildroid.host.HostApi.notifyPackageChanged(name,Intent.ACTION_PACKAGE_REMOVED,false);}catch(Throwable ignored){}}}
    static void deleteTree(File file)throws IOException{
        Path path=file.toPath();
        // Handle symlinks (including dangling symlinks where File.exists() is false) without traversing targets (P1-17).
        if(Files.isSymbolicLink(path)){
            Files.deleteIfExists(path);
            return;
        }
        if(Files.isDirectory(path,LinkOption.NOFOLLOW_LINKS)){
            File[] children=file.listFiles();
            if(children==null)throw new IOException("无法读取卸载目录");
            for(File child:children)deleteTree(child);
        }
        Files.deleteIfExists(path);
    }
    public static synchronized JSONObject compileAppAot(String name,Progress progress)throws Exception{
        long startNs=System.nanoTime();
        JSONObject record=get(name);
        String label=record.optString("label",name);
        try(StopLock stopped=new StopLock(name)){
            File appDir=app(name),recordFile=child(appDir,"record.json");
            File apk=new File(record.getString("apk")).getCanonicalFile();
            File versionDir=apk.getParentFile();
            if(!apk.isFile()||versionDir==null||!versionDir.toPath().startsWith(child(appDir,"versions").getCanonicalFile().toPath())){
                throw new IOException("安装记录中的 APK 路径无效");
            }
            emitProgress(progress,"parse","正在解析应用 APK…",label,3,false,0);
            PackageParser parser=new PackageParser();
            JSONArray splitArr=record.optJSONArray("splitApks");
            PackageParser.Package metadata=parser.parsePackage((splitArr!=null&&splitArr.length()>0)?versionDir:apk,0);
            JSONObject aot=InstallAot.build(metadata,versionDir,record,scaledProgress(progress,5,97,startNs,""));
            record.put("installAot",aot);
            write(recordFile,record);
            emitProgress(progress,"done","AOT 编译完成",label+" · 总耗时 "+formatElapsed(TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs)),100,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
            return aot;
        }
    }
    public static synchronized JSONObject compileAllInstalledAot(boolean onlyMissing,Progress progress)throws Exception{
        long startNs=System.nanoTime();
        List<JSONObject> apps=installed();
        List<JSONObject> targets=new ArrayList<JSONObject>();
        int ready=0,skipped=0,failed=0;
        JSONArray details=new JSONArray();
        for(JSONObject rec:apps){
            if(onlyMissing&&CompatStatusProbe.isAppAotReady(rec)&&!InstallAot.canUpgradeToProfile(rec)&&"saildroid-installer".equals(rec.optJSONObject("installAot")==null?"":rec.optJSONObject("installAot").optString("generator"))){
                skipped++;
            }else{
                targets.add(rec);
            }
        }
        int totalTargets=targets.size();
        if(totalTargets==0){
            emitProgress(progress,"done","全部应用 AOT 已就绪","共检查 "+apps.size()+" 个应用",100,false,0);
            return new JSONObject().put("total",apps.size()).put("ready",ready).put("skipped",skipped).put("failed",failed).put("details",details);
        }
        for(int i=0;i<totalTargets;i++){
            JSONObject rec=targets.get(i);
            String pkg=rec.getString("package");
            String label=rec.optString("label",pkg);
            int sliceStart=(i*100)/totalTargets;
            int sliceEnd=((i+1)*100)/totalTargets;
            String prefix="("+(i+1)+"/"+totalTargets+") "+label+" · ";
            emitProgress(progress,"aot",prefix+"准备编译本机 AOT 缓存…","批量进度 "+(i+1)+"/"+totalTargets,sliceStart,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
            try{
                JSONObject aot=compileAppAot(pkg,scaledProgress(progress,sliceStart,sliceEnd,startNs,prefix));
                String st=aot.optString("status","failed");
                if("ready".equals(st))ready++;
                else if("skipped".equals(st))skipped++;
                else failed++;
                details.put(new JSONObject().put("package",pkg).put("aot",aot));
            }catch(Exception err){
                failed++;
                details.put(new JSONObject().put("package",pkg).put("error",err.getMessage()));
            }
        }
        emitProgress(progress,"done","批量 AOT 编译完成","成功 "+ready+" / 跳过 "+skipped+" / 失败 "+failed,100,false,TimeUnit.NANOSECONDS.toMillis(System.nanoTime()-startNs));
        return new JSONObject().put("total",apps.size()).put("ready",ready).put("skipped",skipped).put("failed",failed).put("details",details);
    }
    public static void launch(String name)throws Exception{JSONObject record=get(name);if(record.isNull("launchActivity"))throw new IOException("此应用没有启动入口");NativeHost.open(name);}
}
