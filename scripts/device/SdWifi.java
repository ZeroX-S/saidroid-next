import android.Manifest;
import android.content.pm.PackageManager;
import android.net.wifi.IWifiManager;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiSsid;
import android.net.wifi.SupplicantState;
import android.net.DhcpInfo;
import android.net.NetworkUtils;
import android.os.Binder;
import android.os.IBinder;
import java.lang.reflect.*;

/** Read-only Wi-Fi radio state backed by the host ConnMan technology. */
public final class SdWifi implements InvocationHandler {
    private static final SdWifi instance=new SdWifi();
    private static final long CACHE_TTL_NS=1_000_000_000L;
    private static int cachedRadioState=-1;
    private static long cachedRadioAt;
    private static int lastLoggedRadioState=-1;
    private static org.json.JSONObject cachedConnNoName;
    private static long cachedConnNoNameAt;
    private static org.json.JSONObject cachedConnWithName;
    private static long cachedConnWithNameAt;
    private static String lastLoggedConnKey;
    private final Binder binder=new Binder();
    private final IWifiManager service;
    private SdWifi(){
        service=(IWifiManager)Proxy.newProxyInstance(IWifiManager.class.getClassLoader(),new Class<?>[]{IWifiManager.class},this);
        binder.attachInterface(service,"android.net.wifi.IWifiManager");
    }
    public static IBinder binder(){return instance.binder;}
    private static boolean permission(String name)throws android.os.RemoteException{
        return SdPackageManagerService.service().checkPermission(name,SdApkPackage.NAME,android.os.Process.myUid()/100000)==PackageManager.PERMISSION_GRANTED;
    }
    private static synchronized org.json.JSONObject connection(boolean includeName)throws org.json.JSONException,android.os.RemoteException{
        if(!permission(Manifest.permission.ACCESS_WIFI_STATE))throw new SecurityException("ACCESS_WIFI_STATE is not declared by this application");
        long now=System.nanoTime();
        if(includeName){
            if(cachedConnWithName!=null&&now-cachedConnWithNameAt<=CACHE_TTL_NS)return cachedConnWithName;
            cachedConnWithName=new org.json.JSONObject(org.saildroid.host.HostApi.wifiConnectionInfo(true));
            cachedConnWithNameAt=now;
            return cachedConnWithName;
        }
        if(cachedConnNoName!=null&&now-cachedConnNoNameAt<=CACHE_TTL_NS)return cachedConnNoName;
        cachedConnNoName=new org.json.JSONObject(org.saildroid.host.HostApi.wifiConnectionInfo(false));
        cachedConnNoNameAt=now;
        return cachedConnNoName;
    }
    private static synchronized int radioState()throws android.os.RemoteException{
        if(SdPackageManagerService.service().checkPermission(Manifest.permission.ACCESS_WIFI_STATE,SdApkPackage.NAME,android.os.Process.myUid()/100000)!=PackageManager.PERMISSION_GRANTED)
            throw new SecurityException("ACCESS_WIFI_STATE is not declared by this application");
        long now=System.nanoTime();
        if(cachedRadioState>=0&&now-cachedRadioAt<=CACHE_TTL_NS)return cachedRadioState;
        int state=org.saildroid.host.HostApi.wifiEnabledState();
        cachedRadioState=state;
        cachedRadioAt=now;
        if(state!=lastLoggedRadioState){
            lastLoggedRadioState=state;
            System.err.println("SDWIFI=radio_state|state="+state+"|source=connman|read_only=true");
        }
        return state;
    }
    private static int ipv4(String address){
        if(address.length()==0)return 0;
        return NetworkUtils.inetAddressToInt((java.net.Inet4Address)NetworkUtils.numericToInetAddress(address));
    }
    private static WifiInfo connectionInfo()throws org.json.JSONException,android.os.RemoteException{
        boolean location=permission(Manifest.permission.ACCESS_FINE_LOCATION)||permission(Manifest.permission.ACCESS_COARSE_LOCATION);
        org.json.JSONObject snapshot=connection(location);
        WifiInfo info=new WifiInfo();
        boolean connected=snapshot.getBoolean("connected");
        info.setSupplicantState(connected?SupplicantState.COMPLETED:SupplicantState.DISCONNECTED);
        info.setBSSID(connected?"02:00:00:00:00:00":"00:00:00:00:00:00");
        info.setRssi(connected?snapshot.optInt("rssi",-55):-127);
        info.setLinkSpeed(connected?snapshot.optInt("linkSpeed",72):-1);
        info.setFrequency(connected?snapshot.optInt("frequency",2412):-1);
        info.setNetworkId(connected?0:-1);
        String address=snapshot.optString("address");
        if(address.length()!=0)info.setInetAddress(NetworkUtils.numericToInetAddress(address));
        if(location&&snapshot.has("name")){
            byte[] bytes=snapshot.getString("name").getBytes(java.nio.charset.StandardCharsets.UTF_8);
            StringBuilder hex=new StringBuilder();
            for(byte value:bytes)hex.append(String.format(java.util.Locale.ROOT,"%02x",value&255));
            info.setSSID(WifiSsid.createFromHex(hex.toString()));
        }
        String connKey=connected+"|"+location;
        if(!connKey.equals(lastLoggedConnKey)){
            lastLoggedConnKey=connKey;
            System.err.println("SDWIFI=connection_info|connected="+connected+"|source=connman|name_authorized="+location);
        }
        return info;
    }
    private static DhcpInfo dhcpInfo()throws org.json.JSONException,android.os.RemoteException{
        org.json.JSONObject snapshot=connection(false);
        DhcpInfo info=new DhcpInfo();
        info.ipAddress=ipv4(snapshot.optString("address"));
        info.netmask=ipv4(snapshot.optString("netmask"));
        info.gateway=ipv4(snapshot.optString("gateway"));
        org.json.JSONArray dns=snapshot.optJSONArray("dns");
        if(dns!=null&&dns.length()>0)info.dns1=ipv4(dns.getString(0));
        if(dns!=null&&dns.length()>1)info.dns2=ipv4(dns.getString(1));
        return info;
    }
    @Override public Object invoke(Object proxy,Method method,Object[] args)throws Throwable{
        String name=method.getName();
        if(name.equals("asBinder"))return binder;
        if(name.equals("toString"))return "ConnMan read-only Wi-Fi state";
        if(name.equals("hashCode"))return System.identityHashCode(proxy);
        if(name.equals("equals"))return proxy==args[0];
        // Android's WifiManager constructor reads this before its first radio
        // query. This adapter has no verbose Wi-Fi packet/event logging and no
        // API to enable it; report that actual adapter policy, not ConnMan's
        // unrelated daemon debug setting.
        if(name.equals("getVerboseLoggingLevel"))return 0;
        if(name.equals("getConnectionInfo"))return connectionInfo();
        if(name.equals("getDhcpInfo"))return dhcpInfo();
        if(name.equals("getSupportedFeatures")){
            if(!permission(Manifest.permission.ACCESS_WIFI_STATE))throw new SecurityException("ACCESS_WIFI_STATE is not declared by this application");
            return org.saildroid.host.HostApi.wifiSupportedFeatures();
        }
        if(name.equals("getWifiEnabledState"))return radioState();
        if(name.equals("getScanResults")||name.equals("getConfiguredNetworks")||name.equals("getPrivilegedConfiguredNetworks")){
            if(!permission(Manifest.permission.ACCESS_WIFI_STATE))throw new SecurityException("ACCESS_WIFI_STATE is not declared by this application");
            if(android.content.pm.ParceledListSlice.class.isAssignableFrom(method.getReturnType()))
                return new android.content.pm.ParceledListSlice(java.util.Collections.emptyList());
            return java.util.Collections.emptyList();
        }
        if(name.equals("isScanAlwaysAvailable")||name.equals("startScan")||name.equals("isMulticastEnabled"))return false;
        if(name.equals("acquireWifiLock")||name.equals("releaseWifiLock"))return true;
        if(name.equals("updateWifiLockWorkSource")||name.equals("acquireMulticastLock")||name.equals("releaseMulticastLock"))return null;
        throw SdRuntimeDiagnostics.unsupported("Host Wi-Fi service",method);
    }
}
