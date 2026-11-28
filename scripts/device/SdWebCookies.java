import android.webkit.CookieManager;
import android.webkit.ValueCallback;
import android.webkit.WebView;
import org.json.JSONArray;
import org.json.JSONObject;
import java.io.File;
import java.net.HttpCookie;
import java.net.URI;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.Map;

/** URL/domain/path-aware Android cookie mirror, synchronized with real WebKit. */
public final class SdWebCookies extends CookieManager {
    public interface Listener { void changed(JSONObject operation); }
    private final Map<String,JSONObject> jar=new LinkedHashMap<String,JSONObject>();
    private final ArrayList<Listener> listeners=new ArrayList<Listener>();
    private final File file;
    private long version;
    private boolean accepted=true;
    private static String key(JSONObject c){return c.optString("domain")+"\n"+c.optString("path")+"\n"+c.optString("name");}
    private static boolean diagnostics(){return System.getenv("SAILDROID_WEBVIEW_DIAGNOSTICS")!=null;}
    public SdWebCookies(){
        File directory=new File(System.getProperty("saidroid.data","/home/art/data/shared"),"saidroid-webview");directory.mkdirs();file=new File(directory,"cookie-mirror.json");
        try{if(file.isFile()&&file.length()<2*1024*1024){byte[] bytes=java.nio.file.Files.readAllBytes(file.toPath());JSONArray entries=new JSONArray(new String(bytes,"UTF-8"));for(int i=0;i<entries.length();i++){JSONObject c=entries.getJSONObject(i);if(c.optLong("expires",0)==0||c.optLong("expires")>System.currentTimeMillis()/1000)jar.put(key(c),c);}}}catch(Exception failure){System.err.println("SDWEBVIEW=cookie_store_read_failed|type="+failure.getClass().getSimpleName());}
    }
    public synchronized void attach(Listener listener){listeners.add(listener);}
    public synchronized void detach(Listener listener){listeners.remove(listener);}
    public synchronized JSONObject snapshot(){
        JSONObject operation=new JSONObject();try{JSONArray entries=new JSONArray();for(JSONObject c:jar.values())entries.put(c);operation.put("op","cookies_sync").put("version",version).put("entries",entries);}catch(Exception failure){throw new IllegalStateException(failure);}return operation;
    }
    public synchronized void nativeSnapshot(JSONArray entries,long seenVersion){
        if(seenVersion<version)return;
        jar.clear();for(int i=0;i<entries.length();i++){JSONObject c=entries.optJSONObject(i);if(c!=null)jar.put(key(c),c);}persist();
        System.err.println("SDWEBVIEW=cookies_synchronized|entries="+jar.size());
    }
    private void persist(){
        try{JSONArray entries=new JSONArray();for(JSONObject c:jar.values())entries.put(c);File temp=new File(file.getParentFile(),".cookie-mirror.tmp");try(java.io.FileOutputStream out=new java.io.FileOutputStream(temp)){out.write(entries.toString().getBytes("UTF-8"));}temp.setReadable(false,false);temp.setWritable(false,false);temp.setReadable(true,true);temp.setWritable(true,true);if(!temp.renameTo(file))throw new java.io.IOException("cookie mirror rename failed");}
        catch(Exception failure){System.err.println("SDWEBVIEW=cookie_store_write_failed|type="+failure.getClass().getSimpleName());}
    }
    private void broadcast(JSONObject operation){for(Listener l:new ArrayList<Listener>(listeners))l.changed(operation);}
    public synchronized void setAcceptCookie(boolean value){accepted=value;}
    public synchronized boolean acceptCookie(){return accepted;}
    public void setAcceptThirdPartyCookies(WebView view,boolean value){} // Engine policy remains explicit in settings.
    public boolean acceptThirdPartyCookies(WebView view){return true;}
    public void setCookie(String url,String value){set(url,value);}
    public void setCookie(String url,String value,ValueCallback<Boolean> callback){boolean success=set(url,value);if(callback!=null)callback.onReceiveValue(success);}
    private static URI normalizeUri(String url) throws Exception {
        String trimmed = url.trim();
        if (trimmed.isEmpty()) return null;
        if (!trimmed.contains("://")) {
            while (trimmed.startsWith(".")) trimmed = trimmed.substring(1);
            trimmed = "https://" + trimmed;
        }
        return new URI(trimmed);
    }
    private synchronized boolean set(String url,String value){
        if(!accepted||url==null||value==null)return false;
        try{
            boolean explicitDotDomain = !url.contains("://") && url.trim().startsWith(".");
            URI uri=normalizeUri(url);if(uri==null)return false;
            String host=uri.getHost();if(host==null)return false;host=host.toLowerCase(java.util.Locale.ROOT);
            String path=uri.getPath();if(path==null||!path.startsWith("/"))path="/";int slash=path.lastIndexOf('/');String defaultPath=slash<=0?"/":path.substring(0,slash);
            String[] segments=value.split(";");
            if(segments.length==0)return false;
            String nameVal=segments[0].trim();
            int equals=nameVal.indexOf('=');if(equals<=0)return false;
            String name=nameVal.substring(0,equals).trim();
            String cookieVal=nameVal.substring(equals+1).trim();
            if(cookieVal.length()>=2&&cookieVal.startsWith("\"")&&cookieVal.endsWith("\""))
                cookieVal=cookieVal.substring(1,cookieVal.length()-1);
            for(int i=0;i<name.length();i++){char ch=name.charAt(i);if(ch<=32||ch>=127||"()<>@,;:\\\"/[]?={}".indexOf(ch)>=0)return false;}
            if(name.isEmpty())return false;
            String domainAttr=explicitDotDomain?host:null;
            String cookiePath=null;
            boolean secure=false,httpOnly=false,hasMaxAge=false,hasExpires=false;
            long maxAge=-1L,expiresEpoch=0L;
            for(int i=1;i<segments.length;i++){
                String attr=segments[i].trim();
                if(attr.isEmpty())continue;
                int aeq=attr.indexOf('=');
                String aname=(aeq<0?attr:attr.substring(0,aeq)).trim().toLowerCase(java.util.Locale.ROOT);
                String aval=aeq<0?"":attr.substring(aeq+1).trim();
                if("secure".equals(aname))secure=true;
                else if("httponly".equals(aname))httpOnly=true;
                else if("domain".equals(aname)&&!aval.isEmpty())domainAttr=aval;
                else if("path".equals(aname)&&!aval.isEmpty())cookiePath=aval;
                else if("max-age".equals(aname)&&!aval.isEmpty()){
                    try{maxAge=Long.parseLong(aval);hasMaxAge=true;}catch(NumberFormatException ignored){}
                }else if("expires".equals(aname)&&!aval.isEmpty()){
                    try{
                        java.util.Date parsed=java.text.DateFormat.getDateTimeInstance().parse(aval);
                        if(parsed!=null){expiresEpoch=parsed.getTime()/1000L;hasExpires=true;}
                    }catch(Exception ignored){
                        try{
                            java.time.ZonedDateTime zdt=java.time.ZonedDateTime.parse(aval,java.time.format.DateTimeFormatter.RFC_1123_DATE_TIME);
                            expiresEpoch=zdt.toEpochSecond();hasExpires=true;
                        }catch(Exception ignored2){}
                    }
                }
            }
            boolean hostOnly=(domainAttr==null);
            String domain;
            if(hostOnly)domain=host;
            else{
                domain=domainAttr.toLowerCase(java.util.Locale.ROOT);
                while(domain.startsWith("."))domain=domain.substring(1);
                if(!host.equals(domain)&&!host.endsWith("."+domain))return false;
            }
            if(cookiePath==null||!cookiePath.startsWith("/"))cookiePath=defaultPath;
            long nowSec=System.currentTimeMillis()/1000L;
            long expires=0L;
            boolean expiredNow=false;
            if(hasMaxAge){
                if(maxAge<=0)expiredNow=true;
                else expires=nowSec+maxAge;
            }else if(hasExpires){
                if(expiresEpoch<=nowSec)expiredNow=true;
                else expires=expiresEpoch;
            }
            boolean session=(!hasMaxAge&&!hasExpires);
            JSONObject item=new JSONObject().put("name",name).put("value",cookieVal).put("domain",hostOnly?domain:"."+domain).put("path",cookiePath).put("secure",secure).put("httpOnly",httpOnly).put("expires",expires).put("session",session);
            if(expiredNow)jar.remove(key(item));else jar.put(key(item),item);
            version++;JSONObject operation=new JSONObject().put("op","cookie_set").put("version",version).put("cookie",item);broadcast(operation);
            persist();return true;
        }catch(Exception failure){System.err.println("SDWEBVIEW=cookie_rejected|type="+failure.getClass().getSimpleName());return false;}
    }
    public synchronized String getCookie(String url){
        if(url==null)return null;
        try{
            URI uri=normalizeUri(url);if(uri==null)return null;
            String host=uri.getHost();if(host==null)return null;host=host.toLowerCase(java.util.Locale.ROOT);String path=uri.getPath();if(path==null||path.isEmpty())path="/";
            ArrayList<JSONObject> found=new ArrayList<JSONObject>();long now=System.currentTimeMillis()/1000;
            for(JSONObject c:jar.values()){
                String domain=c.optString("domain"),bare=domain.startsWith(".")?domain.substring(1):domain;String cp=c.optString("path","/");
                boolean match=host.equals(bare)||(domain.startsWith(".")&&host.endsWith("."+bare));
                if(!match||(c.optBoolean("secure")&&!"https".equalsIgnoreCase(uri.getScheme()))||(c.optLong("expires")>0&&c.optLong("expires")<=now))continue;
                if(!path.equals(cp)&&!(path.startsWith(cp)&&(cp.endsWith("/")||path.charAt(cp.length())=='/')))continue;
                found.add(c);
            }
            Collections.sort(found,new Comparator<JSONObject>(){public int compare(JSONObject a,JSONObject b){return b.optString("path").length()-a.optString("path").length();}});
            StringBuilder text=new StringBuilder();for(JSONObject c:found){if(text.length()>0)text.append("; ");text.append(c.optString("name")).append('=').append(c.optString("value"));}
            if(diagnostics())System.err.println("SDWEBVIEW=cookie_get|matches="+found.size());return text.length()==0?null:text.toString();
        }catch(Exception failure){return null;}
    }
    public String getCookie(String url,boolean privateBrowsing){return getCookie(url);}
    private synchronized boolean clear(boolean sessions){
        boolean changed=false;java.util.Iterator<JSONObject> it=jar.values().iterator();while(it.hasNext()){JSONObject c=it.next();if(!sessions||c.optLong("expires")==0){it.remove();changed=true;}}
        version++;persist();try{broadcast(new JSONObject().put("op","cookies_clear").put("sessions",sessions).put("version",version));}catch(Exception ignored){}return changed;
    }
    public void removeSessionCookie(){clear(true);}
    public void removeSessionCookies(ValueCallback<Boolean> callback){boolean changed=clear(true);if(callback!=null)callback.onReceiveValue(changed);}
    public void removeAllCookie(){clear(false);}
    public void removeAllCookies(ValueCallback<Boolean> callback){boolean changed=clear(false);if(callback!=null)callback.onReceiveValue(changed);}
    public synchronized boolean hasCookies(){return !jar.isEmpty();}
    public boolean hasCookies(boolean privateBrowsing){return hasCookies();}
    public synchronized void removeExpiredCookie(){long now=System.currentTimeMillis()/1000;java.util.Iterator<JSONObject> it=jar.values().iterator();while(it.hasNext()){long expiry=it.next().optLong("expires");if(expiry>0&&expiry<=now)it.remove();}persist();}
    public synchronized void flush(){persist();if(diagnostics())System.err.println("SDWEBVIEW=cookie_flush|entries="+jar.size());}
    protected boolean allowFileSchemeCookiesImpl(){return false;}
    protected void setAcceptFileSchemeCookiesImpl(boolean value){}
}
