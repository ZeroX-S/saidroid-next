import android.net.*;
import java.io.IOException;
import java.net.InetAddress;
import java.net.Inet6Address;
import java.util.*;
import org.json.*;

/** Immutable projection of a complete, read-only host snapshot. No network I/O. */
final class SdConnectivitySnapshot {
    static final class Link {
        final int id,index,type;final String name;final boolean meteredKnown,metered;
        final Network network;final LinkProperties properties;final NetworkCapabilities capabilities;
        Link(int id,int index,String name,int type,LinkProperties lp,NetworkCapabilities nc,boolean known,boolean metered){
            this.id=id;this.index=index;this.name=name;this.type=type;this.network=new Network(id);
            properties=new LinkProperties(lp);capabilities=new NetworkCapabilities(nc);meteredKnown=known;this.metered=metered;
        }
        NetworkInfo info(){
            String label=type==ConnectivityManager.TYPE_WIFI?"WIFI":type==ConnectivityManager.TYPE_MOBILE?"MOBILE":type==ConnectivityManager.TYPE_ETHERNET?"ETHERNET":"UNKNOWN";
            int subtype=type==ConnectivityManager.TYPE_MOBILE?13:0;
            String subtypeLabel=type==ConnectivityManager.TYPE_MOBILE?"LTE":"";
            NetworkInfo v=new NetworkInfo(type,subtype,label,subtypeLabel);v.setIsAvailable(true);v.setDetailedState(capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED)?NetworkInfo.DetailedState.CONNECTED:NetworkInfo.DetailedState.SUSPENDED,null,name);return v;
        }
    }
    static final class Identities {
        private static final int MIN_NET_ID=100,MAX_NET_ID=65535;
        private Map<String,Integer> current=new HashMap<String,Integer>();
        private Set<Integer> used=new HashSet<Integer>();private int next=MIN_NET_ID;
        synchronized Map<String,Integer> assign(Map<String,Integer> requested)throws IOException{
            Map<String,Integer> result=new HashMap<String,Integer>();Set<Integer> nextUsed=new HashSet<Integer>(used);int candidate=next;
            for(String key:new TreeSet<String>(requested.keySet())){
                Integer old=current.get(key);
                if(old!=null&&old>=MIN_NET_ID&&old<=MAX_NET_ID&&!result.containsValue(old)){result.put(key,old);nextUsed.add(old);continue;}
                int rawReq=requested.get(key);
                int id=(rawReq>=MIN_NET_ID&&rawReq<=MAX_NET_ID)?rawReq:(rawReq>=0&&MIN_NET_ID+rawReq<=MAX_NET_ID?MIN_NET_ID+rawReq:-1);
                if(id<MIN_NET_ID||id>MAX_NET_ID||nextUsed.contains(id)||result.containsValue(id)){
                    int chosen=-1;
                    for(int i=0;i<=MAX_NET_ID-MIN_NET_ID;i++){
                        int probe=MIN_NET_ID+((candidate-MIN_NET_ID+i)%(MAX_NET_ID-MIN_NET_ID+1));
                        if(!nextUsed.contains(probe)&&!result.containsValue(probe)){chosen=probe;candidate=probe==MAX_NET_ID?MIN_NET_ID:probe+1;break;}
                    }
                    if(chosen<0){
                        for(int i=0;i<=MAX_NET_ID-MIN_NET_ID;i++){
                            int probe=MIN_NET_ID+((candidate-MIN_NET_ID+i)%(MAX_NET_ID-MIN_NET_ID+1));
                            if(!result.containsValue(probe)){chosen=probe;candidate=probe==MAX_NET_ID?MIN_NET_ID:probe+1;break;}
                        }
                    }
                    if(chosen<0)throw new IOException("Network identity exhausted");
                    id=chosen;
                }
                nextUsed.add(id);result.put(key,id);
            }
            current=result;used=nextUsed;next=candidate;return new HashMap<String,Integer>(result);
        }
    }
    final Map<Integer,Link> links;final Integer active;final String namespace,resolverStatus;
    SdConnectivitySnapshot(Map<Integer,Link>links,Integer active,String namespace,String resolverStatus){
        this.links=Collections.unmodifiableMap(new LinkedHashMap<Integer,Link>(links));this.active=active;this.namespace=namespace;this.resolverStatus=resolverStatus;
    }
    Link activeLink(){return active==null?null:links.get(active);}
    private static InetAddress numeric(String text,int index)throws Exception{
        InetAddress a=NetworkUtils.numericToInetAddress(text);
        if(a instanceof Inet6Address&&a.isLinkLocalAddress())return Inet6Address.getByAddress(null,a.getAddress(),index);
        return a;
    }
    private static JSONArray bounded(JSONObject o,String key,int limit)throws Exception{
        JSONArray a=o.getJSONArray(key);if(a.length()>limit)throw new IOException("Host "+key+" limit");return a;
    }
    private static boolean isValidNetns(String ns){
        if(ns==null||ns.length()<7||!ns.startsWith("net:[")||ns.charAt(ns.length()-1)!=']')return false;
        for(int i=5;i<ns.length()-1;i++){char c=ns.charAt(i);if(c<'0'||c>'9')return false;}
        return true;
    }
    private static boolean isValidDomain(String d){
        if(d==null||d.isEmpty()||d.length()>255)return false;
        for(int i=0;i<d.length();i++){
            char c=d.charAt(i);
            if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='.'||c=='-'))return false;
        }
        return true;
    }
    private static final class Draft {
        int index,type,id;String key,name;boolean known,metered,hasDefault;LinkProperties lp=new LinkProperties();NetworkCapabilities caps=new NetworkCapabilities();
    }
    private static final class ParsedRoute implements Comparable<ParsedRoute> {
        final int family,table,type,oif,prefix,metric,sourcePrefix,tos;
        final boolean multipath;
        final String destination,gateway;
        ParsedRoute(JSONObject r)throws JSONException{
            family=r.getInt("family");
            table=r.getInt("table");
            type=r.getInt("type");
            oif=r.getInt("oif");
            prefix=r.getInt("prefix");
            metric=r.getInt("metric");
            sourcePrefix=r.getInt("sourcePrefix");
            tos=r.getInt("tos");
            multipath=r.getBoolean("multipath");
            destination=r.getString("destination");
            gateway=r.getString("gateway");
        }
        @Override public int compareTo(ParsedRoute o){
            int c=Integer.compare(family,o.family);if(c!=0)return c;
            c=Integer.compare(table,o.table);if(c!=0)return c;
            c=Integer.compare(prefix,o.prefix);if(c!=0)return c;
            c=Integer.compare(metric,o.metric);if(c!=0)return c;
            c=Integer.compare(oif,o.oif);if(c!=0)return c;
            c=Integer.compare(type,o.type);if(c!=0)return c;
            c=destination.compareTo(o.destination);if(c!=0)return c;
            return gateway.compareTo(o.gateway);
        }
    }
    static SdConnectivitySnapshot parse(String json,Identities identities)throws IOException{
        try{
            if(json.length()>262144)throw new IOException("Host snapshot size limit");
            return parse(new JSONObject(json),identities);
        }catch(IOException e){throw e;}catch(Exception e){throw new IOException("Invalid host network snapshot",e);}
    }
    static SdConnectivitySnapshot parse(JSONObject root,Identities identities)throws IOException{
        try{
            if(root.getInt("schema")!=1||!root.getBoolean("complete"))throw new IOException("Incomplete host network snapshot");
            String namespace=root.getString("netns");if(!isValidNetns(namespace))throw new IOException("Host network namespace missing");
            JSONArray la=bounded(root,"links",256),aa=bounded(root,"addresses",1024),ra=bounded(root,"routes",4096),rules=bounded(root,"rules",256);
            Map<Integer,JSONObject> rawLinks=new TreeMap<Integer,JSONObject>();
            for(int i=0;i<la.length();i++){
                JSONObject l=la.getJSONObject(i);int idx=l.getInt("index");String name=l.getString("name");
                if(idx<=0||name.length()==0||name.length()>=16||name.indexOf('/')>=0||rawLinks.put(idx,l)!=null)throw new IOException("Invalid/duplicate host interface");
            }
            // Require standard local/main table rules while ignoring auxiliary
            // ConnMan/VPN per-interface selector rules.
            Map<Integer,Set<Integer>> seen=new HashMap<Integer,Set<Integer>>();
            for(int i=0;i<rules.length();i++){
                JSONObject r=rules.getJSONObject(i);int family=r.getInt("family"),table=r.getInt("table"),priority=r.getInt("priority");
                if(family!=2&&family!=10)continue;
                if(r.getInt("action")!=1||r.getBoolean("selectors"))continue;
                if((table==255&&priority==0)||(table==254&&priority==32766)||(table==253&&priority==32767)){
                    Set<Integer>s=seen.get(family);if(s==null){s=new HashSet<Integer>();seen.put(family,s);}
                    s.add(table);
                }
            }
            if(!seen.containsKey(2)||!seen.get(2).containsAll(Arrays.asList(255,254)))throw new IOException("IPv4 routing policy unavailable");
            if(seen.containsKey(10)&&!seen.get(10).containsAll(Arrays.asList(255,254)))throw new IOException("IPv6 routing policy unavailable");
            Map<Integer,List<JSONObject>> addresses=new HashMap<Integer,List<JSONObject>>();
            for(int i=0;i<aa.length();i++){
                JSONObject a=aa.getJSONObject(i);int index=a.getInt("index"),flags=a.getInt("flags");if(!rawLinks.containsKey(index))throw new IOException("Inconsistent interface/address dump");
                if((flags&(0x40|0x08))!=0)continue; // Tentative/DAD-failed addresses are not usable.
                List<JSONObject>v=addresses.get(index);if(v==null){v=new ArrayList<JSONObject>();addresses.put(index,v);}v.add(a);
            }
            JSONObject serviceRoot=root.getJSONObject("services");JSONArray services=bounded(serviceRoot,"values",128);
            boolean servicesRead="read".equals(serviceRoot.getString("status"));
            Map<Integer,Draft>drafts=new TreeMap<Integer,Draft>();
            for(Map.Entry<Integer,JSONObject>entry:rawLinks.entrySet()){
                int index=entry.getKey();JSONObject raw=entry.getValue();int flags=raw.getInt("flags");
                int operstate=raw.getInt("operstate"),carrier=raw.getInt("carrier");
                if((flags&1)==0||(flags&8)!=0||!addresses.containsKey(index)||carrier==0||operstate==1||operstate==2||operstate==3)continue;
                Draft d=new Draft();d.index=index;d.name=raw.getString("name");d.key=namespace+"/"+index+"/"+d.name;d.lp.setInterfaceName(d.name);d.lp.setMtu(raw.getInt("mtu"));
                List<String>addressValues=new ArrayList<String>();for(JSONObject a:addresses.get(index))addressValues.add(a.getString("address")+"/"+a.getInt("prefix"));Collections.sort(addressValues);
                for(String value:addressValues){int slash=value.lastIndexOf('/');d.lp.addLinkAddress(new LinkAddress(numeric(value.substring(0,slash),index),Integer.parseInt(value.substring(slash+1))));}
                JSONObject service=null;int matches=0;
                if(servicesRead)for(int i=0;i<services.length();i++){
                    JSONObject s=services.getJSONObject(i);String state=s.getString("state");if(s.getString("interface").equals(d.name)&&(state.equals("ready")||state.equals("online"))){service=s;matches++;}
                }
                if(matches!=1)service=null;
                String type=service==null?"":service.getString("type");
                int arpType=raw.getInt("type");
                boolean rawIp=arpType==519||arpType==530;
                d.type=raw.getBoolean("tunnel")?ConnectivityManager.TYPE_NONE:type.equals("wifi")||raw.getBoolean("wireless")?ConnectivityManager.TYPE_WIFI:(type.equals("cellular")||rawIp)?ConnectivityManager.TYPE_MOBILE:
                    (type.equals("ethernet")||(arpType==1&&raw.getBoolean("physical")))?ConnectivityManager.TYPE_ETHERNET:ConnectivityManager.TYPE_NONE;
                d.caps.clearAll();
                if(d.type==ConnectivityManager.TYPE_WIFI)d.caps.addTransportType(NetworkCapabilities.TRANSPORT_WIFI);
                if(d.type==ConnectivityManager.TYPE_MOBILE)d.caps.addTransportType(NetworkCapabilities.TRANSPORT_CELLULAR);
                if(d.type==ConnectivityManager.TYPE_ETHERNET)d.caps.addTransportType(NetworkCapabilities.TRANSPORT_ETHERNET);
                // Explicit adapter policy for its supported host-managed physical links.
                // TRUSTED here does not mean validated Internet or a trusted TLS endpoint.
                if(d.type!=ConnectivityManager.TYPE_NONE){
                    d.caps.addCapability(NetworkCapabilities.NET_CAPABILITY_TRUSTED);
                    d.caps.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_RESTRICTED);
                    d.caps.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN);
                    d.caps.addCapability(NetworkCapabilities.NET_CAPABILITY_FOREGROUND);
                }
                boolean linkUp=(operstate==6&&carrier==1)||(operstate==0&&(flags&1)!=0&&((flags&0x10000)!=0||(flags&0x40)!=0));
                if(linkUp)d.caps.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED);
                if(service!=null){
                    String serviceId=service.optString("serviceId","");
                    if(!serviceId.isEmpty()&&serviceId.indexOf('/')<0&&serviceId.length()<=64){
                        d.key=d.key+"/"+serviceId;
                    }
                    d.known=service.getBoolean("meteredKnown");d.metered=service.getBoolean("metered");
                    if(d.known&&!d.metered)d.caps.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
                    JSONArray dns=bounded(service,"nameservers",64);for(int j=0;j<dns.length();j++)d.lp.addDnsServer(numeric(dns.getString(j),index));
                    JSONArray domains=bounded(service,"domains",64);List<String>names=new ArrayList<String>();
                    for(int j=0;j<domains.length();j++){String domain=domains.getString(j);if(!isValidDomain(domain))throw new IOException("Unsupported DNS search domain");names.add(domain);}
                    if(!names.isEmpty())d.lp.setDomains(String.join(" ",names));
                    String proxyHost=service.optString("proxyHost","");
                    int proxyPort=service.optInt("proxyPort",0);
                    String proxyExcludes=service.optString("proxyExcludes","");
                    if(!proxyHost.isEmpty()&&proxyPort>0&&proxyPort<=65535){
                        d.lp.setHttpProxy(new ProxyInfo(proxyHost,proxyPort,proxyExcludes.isEmpty()?"localhost,127.0.0.1,::1":proxyExcludes));
                    }
                }
                drafts.put(index,d);
            }
            Map<Integer,Integer>defaultIndex=new HashMap<Integer,Integer>(),bestMetric=new HashMap<Integer,Integer>(),bestTable=new HashMap<Integer,Integer>();
            ParsedRoute[] orderedRoutes=new ParsedRoute[ra.length()];
            for(int i=0;i<ra.length();i++)orderedRoutes[i]=new ParsedRoute(ra.getJSONObject(i));
            Arrays.sort(orderedRoutes);
            for(ParsedRoute r:orderedRoutes){
                int family=r.family,table=r.table;if(family!=2&&family!=10)continue;
                if(table!=254&&table!=253)continue;
                if(r.multipath||r.sourcePrefix!=0||r.tos!=0)throw new IOException("Unsupported host route selection");
                int kind=r.type,index=r.oif,prefix=r.prefix;Draft d=drafts.get(index);
                if(d!=null&&(kind==1||kind==7||kind==9)){
                    String destination=r.destination.length()==0?(family==2?"0.0.0.0":"::"):r.destination;
                    String gateway=r.gateway;d.lp.addRoute(new RouteInfo(new IpPrefix(numeric(destination,index),prefix),gateway.length()==0?null:numeric(gateway,index),d.name,kind));
                    if(kind==1&&prefix==0)d.hasDefault=true;
                }
                if(prefix!=0)continue;
                // Unsupported blocking/default forms prevent a guessed usable default.
                if(kind!=1||!rawLinks.containsKey(index))throw new IOException("Unsupported or inconsistent host default route");
                int rank=table==254?0:1,metric=r.metric;if(metric<0)throw new IOException("Unsupported route metric");
                if(!bestTable.containsKey(family)||rank<bestTable.get(family)||(rank==bestTable.get(family)&&metric<bestMetric.get(family))){bestTable.put(family,rank);bestMetric.put(family,metric);defaultIndex.put(family,index);}
                else if(rank==bestTable.get(family)&&metric==bestMetric.get(family)&&index!=defaultIndex.get(family))throw new IOException("Ambiguous equal-cost default routes");
            }
            // Rank even down-link routes before selecting a usable result. When IPv4
            // and IPv6 defaults live on distinct interfaces (e.g. Wi-Fi IPv4 + cellular
            // IPv6), prefer the IPv4 default interface instead of failing all queries.
            Set<Integer>defaults=new LinkedHashSet<Integer>();
            Integer v4Default=defaultIndex.get(2);
            if(v4Default!=null&&drafts.containsKey(v4Default))defaults.add(v4Default);
            for(Integer index:defaultIndex.values())if(drafts.containsKey(index))defaults.add(index);
            Integer selected=defaults.isEmpty()?null:defaults.iterator().next();
            if(selected!=null){Draft d=drafts.get(selected);if(d.type==ConnectivityManager.TYPE_NONE)throw new IOException("Unsupported default link transport");d.caps.addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);}
            Map<Integer,Draft>exposedDrafts=new LinkedHashMap<Integer,Draft>();
            for(Draft d:drafts.values()){
                // A listener must see the same default route that admitted the link.
                if(d.hasDefault&&d.type!=ConnectivityManager.TYPE_NONE)exposedDrafts.put(d.index,d);
            }
            Map<String,Integer>wanted=new HashMap<String,Integer>();for(Draft d:exposedDrafts.values())wanted.put(d.key,d.index);
            Map<String,Integer>ids=identities.assign(wanted);Map<Integer,Link>result=new LinkedHashMap<Integer,Link>();Integer active=null;
            for(Draft d:exposedDrafts.values()){d.id=ids.get(d.key);result.put(d.id,new Link(d.id,d.index,d.name,d.type,d.lp,d.caps,d.known,d.metered));if(selected!=null&&selected==d.index)active=d.id;}
            return new SdConnectivitySnapshot(result,active,namespace,root.getJSONObject("resolver").getString("status"));
        }catch(IOException e){throw e;}catch(Exception e){throw new IOException("Invalid host network snapshot",e);}
    }
}
