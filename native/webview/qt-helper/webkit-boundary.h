// Public opaque WebKit/GLib/libsoup C APIs. Qt and ART objects never cross ABI.
#pragma once
#include "qt56-compat.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QLibrary>
#include <QPointer>
#include <QUrl>
#include <dlfcn.h>
#include <functional>

namespace SdWebApi {
inline QFunctionPointer resolveRaw(const char *soname, const char *name) {
    if (void *sym = dlsym(RTLD_DEFAULT, name))
        return reinterpret_cast<QFunctionPointer>(sym);
    const QString bundled = QCoreApplication::applicationDirPath() + "/../lib/webview/" + QString::fromLatin1(soname);
    if (QFunctionPointer p = QLibrary::resolve(bundled, name))
        return p;
    if (QFunctionPointer p = QLibrary::resolve(QString::fromLatin1(soname), name))
        return p;
    return QLibrary::resolve(QString("/usr/lib64/") + QString::fromLatin1(soname), name);
}
template<class T> T sym(const char *soname, const char *name){return reinterpret_cast<T>(resolveRaw(soname,name));}
template<class T> T web(const char *name){return sym<T>("libWPEWebKit-2.0.so.1",name);}
template<class T> T qtwpe(const char *name){return sym<T>("libqtwpe.so",name);}
template<class T> T wpe(const char *name){return sym<T>("libwpe-1.0.so.1",name);}
template<class T> T glib(const char *name){return sym<T>("libglib-2.0.so.0",name);}
template<class T> T object(const char *name){return sym<T>("libgobject-2.0.so.0",name);}
template<class T> T soup(const char *name){return sym<T>("libsoup-3.0.so.0",name);}
struct List {void *data;List *next,*previous;};
using Async=void(*)(void*,void*,void*);
}
class WebBoundary : public QObject {
    using Emit=std::function<void(const QJsonObject &)>;
    using Load=std::function<void(const QJsonObject &)>;
    void *view=nullptr,*content=nullptr,*cookieManager=nullptr,*script=nullptr,*interceptScript=nullptr;
    Emit send;Load load;
    quint64 sequence=0;long long cookieVersion=0;int cookieWrites=0;
    QHash<quint64,void*> policies,dialogs,fileChoosers;
    QHash<quint64,QString> popups;
    QHash<void*,int> historyIds;int nextHistoryId=1;
    QJsonObject delayedLoad;
    QString programmatic;
    bool snapshotPending=false,snapshotAgain=false;
    QList<QJsonObject> finishedLoads;
    template<class F> bool connectSignal(void *object,const char *name,F function){
        using Connect=unsigned long(*)(void*,const char*,void(*)(),void*,void*,int);
        auto connect=SdWebApi::object<Connect>("g_signal_connect_data");
        return connect&&connect(object,name,reinterpret_cast<void(*)()>(function),this,nullptr,0)!=0;
    }
    void freeError(void *error){auto free=SdWebApi::glib<void(*)(void*)>("g_error_free");if(error&&free)free(error);}
    void releasePolicy(quint64 id,bool handled){
        void *decision=policies.take(id);if(!decision)return;
        auto action=SdWebApi::web<void(*)(void*)>(handled?"webkit_policy_decision_ignore":"webkit_policy_decision_use");
        auto unref=SdWebApi::object<void(*)(void*)>("g_object_unref");
        if(action)action(decision);
        if(unref)unref(decision);
    }
    void releaseDialog(quint64 id,const QJsonObject &answer){
        void *dialog=dialogs.take(id);if(!dialog)return;
        auto type=SdWebApi::web<int(*)(void*)>("webkit_script_dialog_get_dialog_type");
        auto setText=SdWebApi::web<void(*)(void*,const char*)>("webkit_script_dialog_prompt_set_text");
        auto confirm=SdWebApi::web<void(*)(void*,int)>("webkit_script_dialog_confirm_set_confirmed");
        auto close=SdWebApi::web<void(*)(void*)>("webkit_script_dialog_close");
        auto unref=SdWebApi::web<void(*)(void*)>("webkit_script_dialog_unref");
        if(type&&type(dialog)==2&&answer.value("confirmed").toBool()&&setText){QByteArray text=sdJsonStr(answer.value("text")).toUtf8();setText(dialog,text.constData());}
        else if(confirm&&type&&type(dialog)!=0&&type(dialog)!=2)confirm(dialog,answer.value("confirmed").toBool());
        if(close)close(dialog);
        if(unref)unref(dialog);
    }
    void releaseFileChooser(quint64 id,const QJsonArray &files){
        void *req=fileChoosers.take(id);if(!req)return;
        auto selectFiles=SdWebApi::web<void(*)(void*,const char*const*)>("webkit_file_chooser_request_select_files");
        auto cancel=SdWebApi::web<void(*)(void*)>("webkit_file_chooser_request_cancel");
        auto unref=SdWebApi::object<void(*)(void*)>("g_object_unref");
        if(!files.isEmpty()&&selectFiles){
            QList<QByteArray> storage;
            std::vector<const char*> ptrs;
            for(const auto &v:files){
                QByteArray p=sdJsonStr(v).toUtf8();
                if(!p.isEmpty())storage.append(p);
            }
            for(const auto &s:storage)ptrs.push_back(s.constData());
            ptrs.push_back(nullptr);
            if(ptrs.size()>1)selectFiles(req,ptrs.data());
            else if(cancel)cancel(req);
        }else if(cancel){
            cancel(req);
        }
        if(unref)unref(req);
    }
    bool fileChooser(void *req){
        auto getMimes=SdWebApi::web<const char*const*(*)(void*)>("webkit_file_chooser_request_get_mime_types");
        auto getMulti=SdWebApi::web<int(*)(void*)>("webkit_file_chooser_request_get_select_multiple");
        auto ref=SdWebApi::object<void*(*)(void*)>("g_object_ref");
        if(!req||!ref)return false;
        QJsonArray accept;
        if(getMimes){
            const char *const *list=getMimes(req);
            if(list){for(int i=0;list[i];++i)accept.append(QString::fromUtf8(list[i]));}
        }
        bool multi=getMulti&&getMulti(req)!=0;
        const quint64 id=++sequence;
        fileChoosers.insert(id,ref(req));
        send(sdJsonObj({{"event","file_chooser"},{"id",double(id)},{"accept",accept},{"multiple",multi}}));
        QTimer::singleShot(120000,this,[this,id]{if(fileChoosers.contains(id))releaseFileChooser(id,QJsonArray());});
        return true;
    }
    bool responsePolicy(void *decision){
        auto isSupported=SdWebApi::web<int(*)(void*)>("webkit_response_policy_decision_is_mime_type_supported");
        auto getResp=SdWebApi::web<void*(*)(void*)>("webkit_response_policy_decision_get_response");
        auto getReq=SdWebApi::web<void*(*)(void*)>("webkit_response_policy_decision_get_request");
        auto getUri=SdWebApi::web<const char*(*)(void*)>("webkit_uri_response_get_uri");
        auto getReqUri=SdWebApi::web<const char*(*)(void*)>("webkit_uri_request_get_uri");
        auto getMime=SdWebApi::web<const char*(*)(void*)>("webkit_uri_response_get_mime_type");
        auto getLen=SdWebApi::web<quint64(*)(void*)>("webkit_uri_response_get_content_length");
        auto getHeaders=SdWebApi::web<void*(*)(void*)>("webkit_uri_response_get_http_headers");
        auto getSuggested=SdWebApi::web<const char*(*)(void*)>("webkit_uri_response_get_suggested_filename");
        auto headerOne=SdWebApi::soup<const char*(*)(void*,const char*)>("soup_message_headers_get_one");
        auto ignore=SdWebApi::web<void(*)(void*)>("webkit_policy_decision_ignore");
        if(!isSupported||!getResp||!ignore)return false;
        void *resp=getResp(decision);
        if(!resp)return false;
        QString disposition;
        if(getHeaders&&headerOne){
            void *hdrs=getHeaders(resp);
            const char *cd=hdrs?headerOne(hdrs,"Content-Disposition"):nullptr;
            if(cd)disposition=QString::fromUtf8(cd);
        }
        bool attachment=disposition.trimmed().startsWith("attachment",Qt::CaseInsensitive);
        bool supported=isSupported(decision)!=0;
        if(supported&&!attachment)return false;
        const char *u=getUri?getUri(resp):nullptr;
        if((!u||!*u)&&getReq&&getReqUri){void *r=getReq(decision);if(r)u=getReqUri(r);}
        const char *mime=getMime?getMime(resp):nullptr;
        const char *sugg=getSuggested?getSuggested(resp):nullptr;
        if(disposition.isEmpty()&&sugg&&*sugg)disposition=QString("attachment; filename=\"%1\"").arg(QString::fromUtf8(sugg));
        quint64 len=getLen?getLen(resp):0;
        send(sdJsonObj({{"event","download"},{"url",QString::fromUtf8(u?u:"")},{"mimeType",QString::fromUtf8(mime?mime:"application/octet-stream")},{"contentDisposition",disposition},{"contentLength",double(len)}}));
        ignore(decision);
        return true;
    }
    bool policy(void *decision,int type){
        if(type==2)return responsePolicy(decision);
        if(type!=0&&type!=1)return false;
        auto getAction=SdWebApi::web<void*(*)(void*)>("webkit_navigation_policy_decision_get_navigation_action");
        auto getRequest=SdWebApi::web<void*(*)(void*)>("webkit_navigation_action_get_request");
        auto getUri=SdWebApi::web<const char*(*)(void*)>("webkit_uri_request_get_uri");
        auto getMethod=SdWebApi::web<const char*(*)(void*)>("webkit_uri_request_get_http_method");
        auto gesture=SdWebApi::web<int(*)(void*)>("webkit_navigation_action_is_user_gesture");
        auto redirect=SdWebApi::web<int(*)(void*)>("webkit_navigation_action_is_redirect");
        auto frameName=SdWebApi::web<const char*(*)(void*)>("webkit_navigation_action_get_frame_name");
        auto ref=SdWebApi::object<void*(*)(void*)>("g_object_ref");
        if(!getAction||!getRequest||!getUri||!ref)return false;
        void *action=getAction(decision),*request=action?getRequest(action):nullptr;if(!request)return false;
        QString url=QString::fromUtf8(getUri(request));const char *rawMethod=getMethod?getMethod(request):nullptr;QString method=rawMethod?QString::fromUtf8(rawMethod):"GET";
        if(url==programmatic&&type==0){programmatic.clear();return false;}
        // Android does not run shouldOverrideUrlLoading for application HTML
        // and URL loads or POST form submissions. WebKit retains native POST.
        if(method!="GET"||url=="about:blank")return false;
        const quint64 id=++sequence;policies.insert(id,ref(decision));
        const char *frame=frameName?frameName(action):nullptr;
        send(sdJsonObj({{"event","navigation"},{"id",double(id)},{"url",url},{"method",method},
            {"gesture",bool(gesture&&gesture(action))},{"redirect",bool(redirect&&redirect(action))},
            {"mainFrame",!frame||!*frame},{"newWindow",type==1}}));
        QTimer::singleShot(8000,this,[this,id]{if(policies.contains(id)){releasePolicy(id,true);send(sdJsonObj({{"event","navigation_timeout"}}));}});
        return true;
    }
    void popup(void *action){
        auto request=SdWebApi::web<void*(*)(void*)>("webkit_navigation_action_get_request");
        auto uri=SdWebApi::web<const char*(*)(void*)>("webkit_uri_request_get_uri");
        auto gesture=SdWebApi::web<int(*)(void*)>("webkit_navigation_action_is_user_gesture");
        void *r=request?request(action):nullptr;if(!r||!uri)return;
        QString url=QString::fromUtf8(uri(r));quint64 id=++sequence;popups.insert(id,url);
        send(sdJsonObj({{"event","navigation"},{"id",double(id)},{"url",url},{"method","GET"},{"gesture",bool(gesture&&gesture(action))},{"redirect",false},{"mainFrame",true},{"newWindow",true}}));
        QTimer::singleShot(8000,this,[this,id]{popups.remove(id);});
    }
    bool dialog(void *object){
        auto type=SdWebApi::web<int(*)(void*)>("webkit_script_dialog_get_dialog_type");
        auto message=SdWebApi::web<const char*(*)(void*)>("webkit_script_dialog_get_message");
        auto defaultText=SdWebApi::web<const char*(*)(void*)>("webkit_script_dialog_prompt_get_default_text");
        auto ref=SdWebApi::web<void*(*)(void*)>("webkit_script_dialog_ref");
        auto uri=SdWebApi::web<const char*(*)(void*)>("webkit_web_view_get_uri");
        if(!type||!message||!ref)return false;
        const int kind=type(object);QString text=QString::fromUtf8(message(object));
        const quint64 id=++sequence;dialogs.insert(id,ref(object));
        const QString initial=kind==2&&defaultText?QString::fromUtf8(defaultText(object)):QString();
        if(kind==2&&text=="__SAILDROID_NATIVE_BRIDGE_V1__"){
            const auto doc=QJsonDocument::fromJson(initial.toUtf8());
            if(initial.size()>1024*1024||!doc.isObject()){releaseDialog(id,QJsonObject());return true;}
            send(sdJsonObj({{"event","js_interface"},{"id",double(id)},{"request",doc.object()}}));
        }else if(kind==2&&text=="__SAILDROID_RESOURCE_INTERCEPT_V1__"){
            const auto doc=QJsonDocument::fromJson(initial.toUtf8());
            if(initial.size()>65536||!doc.isObject()){releaseDialog(id,QJsonObject());return true;}
            send(sdJsonObj({{"event","resource_intercept"},{"id",double(id)},{"request",doc.object()}}));
        }else send(sdJsonObj({{"event","js_dialog"},{"id",double(id)},{"kind",kind},{"message",text},{"default",initial},{"url",uri?QString::fromUtf8(uri(view)):QString()}}));
        QTimer::singleShot(8000,this,[this,id]{if(dialogs.contains(id)){releaseDialog(id,QJsonObject());send(sdJsonObj({{"event","script_callback_timeout"}}));}});
        return true;
    }
    void scripts(const QJsonObject &interfaces){
        auto create=SdWebApi::web<void*(*)(const char*,int,int,const char*const*,const char*const*)>("webkit_user_script_new");
        auto add=SdWebApi::web<void(*)(void*,void*)>("webkit_user_content_manager_add_script");
        auto remove=SdWebApi::web<void(*)(void*,void*)>("webkit_user_content_manager_remove_script");
        auto unref=SdWebApi::web<void(*)(void*)>("webkit_user_script_unref");
        if(!content||!create||!add||!remove||!unref){send(sdJsonObj({{"event","error"},{"message","Java interface injection ABI unavailable"}}));return;}
        if(script){remove(content,script);unref(script);script=nullptr;}
        QByteArray source="(function(){'use strict';const nativePrompt=window.prompt.bind(window);const interfaces=";
        source+=QJsonDocument(interfaces).toJson(QJsonDocument::Compact);
        source+=";Object.keys(interfaces).forEach(function(name){const object={};interfaces[name].forEach(function(method){object[method]=function(){const raw=nativePrompt('__SAILDROID_NATIVE_BRIDGE_V1__',JSON.stringify({name:name,method:method,args:Array.prototype.slice.call(arguments)}));if(raw===null)throw new Error('Native bridge cancelled');const result=JSON.parse(raw);if(!result.ok)throw new Error(result.error||'Native bridge failed');return result.undefined?undefined:result.value;};});Object.defineProperty(window,name,{value:object,writable:true,configurable:true});});})();";
        script=create(source.constData(),0,0,nullptr,nullptr);if(script)add(content,script);
    }
    void installResourceInterceptor(const QString &host){
        auto create=SdWebApi::web<void*(*)(const char*,int,int,const char*const*,const char*const*)>("webkit_user_script_new");
        auto add=SdWebApi::web<void(*)(void*,void*)>("webkit_user_content_manager_add_script");
        auto remove=SdWebApi::web<void(*)(void*,void*)>("webkit_user_content_manager_remove_script");
        auto unref=SdWebApi::web<void(*)(void*)>("webkit_user_script_unref");
        if(!content||!create||!add||!remove||!unref)return;
        if(interceptScript){remove(content,interceptScript);unref(interceptScript);interceptScript=nullptr;}
        if(host.isEmpty())return;
        QByteArray hostJson=QJsonDocument(sdJsonArr({host})).toJson(QJsonDocument::Compact);
        QByteArray source="(function(){'use strict';const targetHost=(";
        source+=hostJson;
        source+=")[0];const nativePrompt=window.prompt.bind(window);const blobCache=Object.create(null);const rawCache=Object.create(null);";
        source+="function resolveTarget(u){if(!u||typeof u!=='string')return null;if(u.indexOf('data:')===0||u.indexOf('blob:')===0||u.indexOf('javascript:')===0)return null;try{const p=new URL(u,document.baseURI||window.location.href);if(p.hostname===targetHost)return p.href;}catch(e){}return null;}";
        source+="function fetchRaw(abs){if(abs in rawCache)return rawCache[abs];try{const raw=nativePrompt('__SAILDROID_RESOURCE_INTERCEPT_V1__',JSON.stringify({url:abs}));if(!raw){rawCache[abs]=null;return null;}const res=JSON.parse(raw);if(!res||!res.ok||typeof res.body!=='string'){rawCache[abs]=null;return null;}const bin=atob(res.body);const u8=new Uint8Array(bin.length);for(let i=0;i<bin.length;i++)u8[i]=bin.charCodeAt(i);const out={bytes:u8,mime:res.mime||'application/octet-stream',status:res.status||200};rawCache[abs]=out;return out;}catch(e){return null;}}";
        source+="function toBlobUrl(abs){if(abs in blobCache)return blobCache[abs];const r=fetchRaw(abs);if(!r){blobCache[abs]=null;return null;}const b=URL.createObjectURL(new Blob([r.bytes],{type:r.mime}));blobCache[abs]=b;return b;}";
        source+="function rewrite(u){const abs=resolveTarget(u);if(!abs)return u;const b=toBlobUrl(abs);return b||u;}";
        source+="function hookProp(proto,prop){const d=Object.getOwnPropertyDescriptor(proto,prop);if(!d||!d.set)return;Object.defineProperty(proto,prop,{configurable:true,enumerable:d.enumerable,get:d.get,set:function(v){return d.set.call(this,rewrite(v));}});}";
        source+="hookProp(HTMLScriptElement.prototype,'src');hookProp(HTMLLinkElement.prototype,'href');hookProp(HTMLImageElement.prototype,'src');";
        source+="const origSetAttr=Element.prototype.setAttribute;Element.prototype.setAttribute=function(name,val){const n=String(name).toLowerCase();if((n==='src'&&(this.tagName==='SCRIPT'||this.tagName==='IMG'))||(n==='href'&&this.tagName==='LINK')){val=rewrite(val);}return origSetAttr.call(this,name,val);};";
        source+="const origFetch=window.fetch;if(origFetch){window.fetch=function(input,init){const u=typeof input==='string'?input:(input&&input.url?input.url:'');const abs=resolveTarget(u);if(abs){const r=fetchRaw(abs);if(r)return Promise.resolve(new Response(r.bytes,{status:r.status,headers:{'Content-Type':r.mime}}));}return origFetch.apply(this,arguments);};}";
        source+="const origOpen=XMLHttpRequest.prototype.open,origSend=XMLHttpRequest.prototype.send;";
        source+="XMLHttpRequest.prototype.open=function(m,u){this.__sdUrl=resolveTarget(u);return origOpen.apply(this,arguments);};";
        source+="XMLHttpRequest.prototype.send=function(){if(this.__sdUrl){const r=fetchRaw(this.__sdUrl);if(r){const self=this;setTimeout(function(){const text=new TextDecoder('utf-8').decode(r.bytes);Object.defineProperty(self,'readyState',{value:4,configurable:true});Object.defineProperty(self,'status',{value:r.status,configurable:true});Object.defineProperty(self,'responseText',{value:text,configurable:true});Object.defineProperty(self,'response',{value:self.responseType==='arraybuffer'?r.bytes.buffer:text,configurable:true});if(typeof self.onreadystatechange==='function')self.onreadystatechange();if(typeof self.onload==='function')self.onload();self.dispatchEvent(new Event('load'));},0);return;}}return origSend.apply(this,arguments);};";
        source+="})();";
        interceptScript=create(source.constData(),0,0,nullptr,nullptr);if(interceptScript)add(content,interceptScript);
    }
    void drainCookies(){
        if(cookieWrites)return;
        snapshot();
        if(!delayedLoad.isEmpty()){QJsonObject next(delayedLoad);const QJsonObject empty;delayedLoad=empty;if(!command(next))load(next);}
    }
    void cookieFinished(void *result,bool replacing){
        auto finish=SdWebApi::web<int(*)(void*,void*,void**)>(replacing?"webkit_cookie_manager_replace_cookies_finish":"webkit_cookie_manager_add_cookie_finish");
        void *error=nullptr;bool success=finish&&finish(cookieManager,result,&error);freeError(error);
        if(!success)send(sdJsonObj({{"event","cookie_error"},{"message","Cookie operation rejected by WebKit"}}));
        if(cookieWrites>0)--cookieWrites;
        drainCookies();
    }
    void setCookie(const QJsonObject &cookie){
        auto create=SdWebApi::soup<void*(*)(const char*,const char*,const char*,const char*,int)>("soup_cookie_new");
        auto secure=SdWebApi::soup<void(*)(void*,int)>("soup_cookie_set_secure");
        auto http=SdWebApi::soup<void(*)(void*,int)>("soup_cookie_set_http_only");
        auto add=SdWebApi::web<void(*)(void*,void*,void*,SdWebApi::Async,void*)>("webkit_cookie_manager_add_cookie");
        auto free=SdWebApi::soup<void(*)(void*)>("soup_cookie_free");
        if(!create||!secure||!http||!add||!free||!cookieManager)return;
        const QByteArray name=sdJsonStr(cookie.value("name")).toUtf8(),value=sdJsonStr(cookie.value("value")).toUtf8(),domain=sdJsonStr(cookie.value("domain")).toUtf8(),path=sdJsonStr(cookie.value("path")).toUtf8();
        qint64 expires=qint64(cookie.value("expires").toDouble());
        int age=cookie.value("session").toBool(expires==0)?-1:int(qBound<qint64>(0,expires-QDateTime::currentMSecsSinceEpoch()/1000,2147483647));
        void *item=create(name.constData(),value.constData(),domain.constData(),path.constData(),age);if(!item)return;
        secure(item,cookie.value("secure").toBool());http(item,cookie.value("httpOnly").toBool());++cookieWrites;
        auto *owner=new QPointer<WebBoundary>(this);
        add(cookieManager,item,nullptr,+[](void*,void *result,void *data){std::unique_ptr<QPointer<WebBoundary>> owner(static_cast<QPointer<WebBoundary>*>(data));if(*owner)(*owner)->cookieFinished(result,false);},owner);free(item);
    }
    void clearCookies(bool sessions){
        auto get=SdWebApi::web<void(*)(void*,void*,SdWebApi::Async,void*)>("webkit_cookie_manager_get_all_cookies");
        if(!get)return;
        ++cookieWrites;
        struct Clear {QPointer<WebBoundary> owner;bool sessions;};auto *call=new Clear{this,sessions};
        get(cookieManager,nullptr,+[](void *manager,void *result,void *data){
            std::unique_ptr<Clear> call(static_cast<Clear*>(data));if(!call->owner)return;WebBoundary *self=call->owner;
            auto finish=SdWebApi::web<SdWebApi::List*(*)(void*,void*,void**)>("webkit_cookie_manager_get_all_cookies_finish");
            auto expires=SdWebApi::soup<void*(*)(void*)>("soup_cookie_get_expires");
            auto append=SdWebApi::glib<SdWebApi::List*(*)(SdWebApi::List*,void*)>("g_list_append");
            auto freeList=SdWebApi::glib<void(*)(SdWebApi::List*)>("g_list_free");
            auto freeCookie=SdWebApi::soup<void(*)(void*)>("soup_cookie_free");
            auto replace=SdWebApi::web<void(*)(void*,SdWebApi::List*,void*,SdWebApi::Async,void*)>("webkit_cookie_manager_replace_cookies");
            void *error=nullptr;SdWebApi::List *list=finish?finish(manager,result,&error):nullptr,*keep=nullptr;
            self->freeError(error);
            if(call->sessions&&expires&&append)for(auto *p=list;p;p=p->next)if(expires(p->data))keep=append(keep,p->data);
            if(replace){auto *owner=new QPointer<WebBoundary>(self);replace(manager,keep,nullptr,+[](void*,void *r,void *d){std::unique_ptr<QPointer<WebBoundary>> owner(static_cast<QPointer<WebBoundary>*>(d));if(*owner)(*owner)->cookieFinished(r,true);},owner);}
            else{if(self->cookieWrites>0)--self->cookieWrites;self->drainCookies();}
            if(freeList)freeList(keep);
            for(auto *p=list;p;p=p->next)if(freeCookie)freeCookie(p->data);
            if(freeList)freeList(list);
        },call);
    }
    void snapshot(){
        if(!cookieManager)return;
        if(cookieWrites||snapshotPending){snapshotAgain=true;return;}
        snapshotAgain=false;
        auto get=SdWebApi::web<void(*)(void*,void*,SdWebApi::Async,void*)>("webkit_cookie_manager_get_all_cookies");if(!get)return;
        snapshotPending=true;
        struct Read {QPointer<WebBoundary> owner;long long version;};auto *call=new Read{this,cookieVersion};
        get(cookieManager,nullptr,+[](void *manager,void *result,void *data){
            std::unique_ptr<Read> call(static_cast<Read*>(data));if(!call->owner)return;WebBoundary *self=call->owner;self->snapshotPending=false;
            auto finish=SdWebApi::web<SdWebApi::List*(*)(void*,void*,void**)>("webkit_cookie_manager_get_all_cookies_finish");
            auto name=SdWebApi::soup<const char*(*)(void*)>("soup_cookie_get_name"),value=SdWebApi::soup<const char*(*)(void*)>("soup_cookie_get_value"),domain=SdWebApi::soup<const char*(*)(void*)>("soup_cookie_get_domain"),path=SdWebApi::soup<const char*(*)(void*)>("soup_cookie_get_path");
            auto secure=SdWebApi::soup<int(*)(void*)>("soup_cookie_get_secure"),http=SdWebApi::soup<int(*)(void*)>("soup_cookie_get_http_only");
            auto expires=SdWebApi::soup<void*(*)(void*)>("soup_cookie_get_expires");auto unixTime=SdWebApi::glib<qint64(*)(void*)>("g_date_time_to_unix");
            auto freeCookie=SdWebApi::soup<void(*)(void*)>("soup_cookie_free");auto freeList=SdWebApi::glib<void(*)(SdWebApi::List*)>("g_list_free");
            void *error=nullptr;auto *list=finish?finish(manager,result,&error):nullptr;QJsonArray entries;
            if(!error&&name&&value&&domain&&path&&secure&&http&&expires&&unixTime){
                for(auto *p=list;p;p=p->next){void *c=p->data,*expiry=expires(c);entries.append(sdJsonObj({{"name",QString::fromUtf8(name(c))},{"value",QString::fromUtf8(value(c))},{"domain",QString::fromUtf8(domain(c))},{"path",QString::fromUtf8(path(c))},{"secure",bool(secure(c))},{"httpOnly",bool(http(c))},{"expires",expiry?double(unixTime(expiry)):0.0},{"session",!expiry}}));}
                self->send(sdJsonObj({{"event","cookies"},{"version",double(call->version)},{"entries",entries}}));
            }
            self->freeError(error);for(auto *p=list;p;p=p->next)if(freeCookie)freeCookie(p->data);if(freeList)freeList(list);
            auto finished=self->finishedLoads;self->finishedLoads.clear();for(auto event:finished)self->send(event);
            if(self->snapshotAgain)QTimer::singleShot(0,self,[self]{self->snapshot();});
        },call);
    }
public:
    WebBoundary(void *webView,Emit callback,Load navigate,QObject *parent):QObject(parent),view(webView),send(callback),load(navigate){}
    bool initialize(){
        auto manager=SdWebApi::web<void*(*)(void*)>("webkit_web_view_get_user_content_manager");
        auto context=SdWebApi::web<void*(*)(void*)>("webkit_web_view_get_context");
        auto cookies=SdWebApi::web<void*(*)(void*)>("webkit_web_context_get_cookie_manager");
        auto session=SdWebApi::web<void*(*)(void*)>("webkit_web_view_get_network_session");
        auto sessionCookies=SdWebApi::web<void*(*)(void*)>("webkit_network_session_get_cookie_manager");
        auto persistent=SdWebApi::web<void(*)(void*,const char*,int)>("webkit_cookie_manager_set_persistent_storage");
        if(!manager||!persistent)return false;
        content=manager(view);cookieManager=session&&sessionCookies?sessionCookies(session(view)):context&&cookies?cookies(context(view)):nullptr;
        if(!content||!cookieManager)return false;
        QByteArray file=(QString::fromLocal8Bit(qgetenv("HOME"))+"/cookies.sqlite").toUtf8();persistent(cookieManager,file.constData(),1);
        if(auto setPolicy=SdWebApi::web<void(*)(void*,int)>("webkit_cookie_manager_set_accept_policy"))setPolicy(cookieManager,0);
        bool ok=connectSignal(view,"decide-policy",+[](void*,void *decision,int type,void *data)->int{return static_cast<WebBoundary*>(data)->policy(decision,type);});
        ok=connectSignal(view,"create",+[](void*,void *action,void *data)->void*{static_cast<WebBoundary*>(data)->popup(action);return nullptr;})&&ok;
        ok=connectSignal(view,"script-dialog",+[](void*,void *dialog,void *data)->int{return static_cast<WebBoundary*>(data)->dialog(dialog);})&&ok;
        ok=connectSignal(view,"load-changed",+[](void *webView,int state,void *data){
            auto *self=static_cast<WebBoundary*>(data);
            if(state==2){
                self->flushFinishedLoads();
                auto uri=SdWebApi::web<const char*(*)(void*)>("webkit_web_view_get_uri");
                const char *u=uri?uri(webView):nullptr;
                self->send(sdJsonObj({{"event","document_committed"},{"url",QString::fromUtf8(u?u:"")}}));
            }
        })&&ok;
        ok=connectSignal(cookieManager,"changed",+[](void*,void *data){auto *self=static_cast<WebBoundary*>(data);QTimer::singleShot(0,self,[self]{self->snapshot();});})&&ok;
        (void)connectSignal(view,"run-file-chooser",+[](void*,void *req,void *data)->int{return static_cast<WebBoundary*>(data)->fileChooser(req);});
        static const bool traceResources = (::getenv("SAILDROID_WEBVIEW_CONSOLE") && std::strcmp(::getenv("SAILDROID_WEBVIEW_CONSOLE"), "1") == 0);
        if (traceResources) {
            (void)connectSignal(view,"resource-load-started",+[](void*,void *resource,void *request,void *data){
                auto *self=static_cast<WebBoundary*>(data);
                auto getUri=SdWebApi::web<const char*(*)(void*)>("webkit_uri_request_get_uri");
                const char *u=getUri&&request?getUri(request):nullptr;
                if(u&&strncmp(u,"data:",5)!=0&&strncmp(u,"blob:",5)!=0){
                    fprintf(stderr,"SDWEBHOST=resource_start|uri=%s\n",u);fflush(stderr);
                    if(resource){
                        self->connectSignal(resource,"failed",+[](void *res,void *error,void*){
                            auto resUri=SdWebApi::web<const char*(*)(void*)>("webkit_web_resource_get_uri");
                            const char *ru=resUri&&res?resUri(res):nullptr;
                            struct GErr{unsigned domain;int code;char *message;};
                            const char *msg=error&&static_cast<GErr*>(error)->message?static_cast<GErr*>(error)->message:"unknown";
                            fprintf(stderr,"SDWEBHOST=resource_failed|uri=%s|err=%s\n",ru?ru:"",msg);
                            fflush(stderr);
                        });
                    }
                }
            });
        }
        return ok;
    }
    void history(){
        auto listFor=SdWebApi::web<void*(*)(void*)>("webkit_web_view_get_back_forward_list");
        auto length=SdWebApi::web<unsigned(*)(void*)>("webkit_back_forward_list_get_length");
        auto back=SdWebApi::web<SdWebApi::List*(*)(void*,unsigned)>("webkit_back_forward_list_get_back_list_with_limit");
        auto nth=SdWebApi::web<void*(*)(void*,int)>("webkit_back_forward_list_get_nth_item");
        auto uri=SdWebApi::web<const char*(*)(void*)>("webkit_back_forward_list_item_get_uri");
        auto original=SdWebApi::web<const char*(*)(void*)>("webkit_back_forward_list_item_get_original_uri");
        auto title=SdWebApi::web<const char*(*)(void*)>("webkit_back_forward_list_item_get_title");
        auto freeList=SdWebApi::glib<void(*)(SdWebApi::List*)>("g_list_free");
        if(!listFor||!length||!back||!nth||!uri||!original||!title||!freeList){send(sdJsonObj({{"event","error"},{"message","WebKit history ABI unavailable"}}));return;}
        void *list=listFor(view);unsigned size=length(list);if(size>10000){send(sdJsonObj({{"event","error"},{"message","WebKit history exceeds transport bound"}}));return;}
        int index=0;auto *prior=back(list,size);for(auto *entry=prior;entry;entry=entry->next)index++;freeList(prior);
        auto ref=SdWebApi::object<void*(*)(void*)>("g_object_ref");if(!ref)return;
        QJsonArray items;for(unsigned i=0;i<size;i++){void *item=nth(list,int(i)-index);if(!item)return;if(!historyIds.contains(item)){historyIds.insert(ref(item),nextHistoryId++);}const char *u=uri(item),*o=original(item),*t=title(item);items.append(sdJsonObj({{"id",historyIds.value(item)},{"url",QString::fromUtf8(u?u:"")},{"original",QString::fromUtf8(o?o:"")},{"title",QString::fromUtf8(t?t:"")}}));}
        send(sdJsonObj({{"event","history"},{"index",size?index:-1},{"items",items},{"back",index>0},{"forward",index+1<int(size)}}));
    }
    void flushFinishedLoads(){
        if(finishedLoads.isEmpty())return;
        auto finished=finishedLoads;finishedLoads.clear();
        for(auto &event:finished)send(event);
    }
    void loaded(const QJsonObject &event){history();finishedLoads.append(event);snapshot();}
    bool command(const QJsonObject &object){
        QString op=sdJsonStr(object.value("op"));
        if(op=="history_go"){
            auto listFor=SdWebApi::web<void*(*)(void*)>("webkit_web_view_get_back_forward_list");auto nth=SdWebApi::web<void*(*)(void*,int)>("webkit_back_forward_list_get_nth_item");auto go=SdWebApi::web<void(*)(void*,void*)>("webkit_web_view_go_to_back_forward_list_item");
            if(!listFor||!nth||!go){send(sdJsonObj({{"event","error"},{"message","WebKit history navigation ABI unavailable"}}));return true;}void *item=nth(listFor(view),object.value("steps").toInt());if(item)go(view,item);return true;
        }
        if(op=="interfaces"){scripts(object.value("interfaces").toObject());return true;}
        if(op=="js_interface_reply"||op=="js_dialog_reply"){releaseDialog(quint64(object.value("id").toDouble()),object);return true;}
        if(op=="file_chooser_reply"){releaseFileChooser(quint64(object.value("id").toDouble()),object.value("files").toArray());return true;}
        if(op=="navigation_reply"){
            const quint64 id=quint64(object.value("id").toDouble());bool handled=object.value("handled").toBool();
            if(popups.contains(id)){
                QString url=popups.take(id);if(!handled){QJsonObject next=sdJsonObj({{"op","load"},{"url",url}});if(!command(next))load(next);}return true;
            }
            if(object.value("newWindow").toBool()&&!handled){releasePolicy(id,true);QJsonObject next=sdJsonObj({{"op","load"},{"url",object.value("url")}});programmatic=sdJsonStr(object.value("url"));load(next);}
            else releasePolicy(id,handled);
            return true;
        }
        if(op=="cookies_sync"){
            cookieVersion=qMax(cookieVersion,qint64(object.value("version").toDouble()));
            const auto entries=object.value("entries").toArray();for(auto c:entries)setCookie(c.toObject());
            if(!cookieWrites)snapshot();
            return true;
        }
        if(op=="cookie_set"){cookieVersion=qMax(cookieVersion,qint64(object.value("version").toDouble()));setCookie(object.value("cookie").toObject());return true;}
        if(op=="cookies_clear"){cookieVersion=qMax(cookieVersion,qint64(object.value("version").toDouble()));clearCookies(object.value("sessions").toBool());return true;}
        if(op=="load"||op=="post"){
            if(cookieWrites){delayedLoad=object;return true;}
            programmatic = object.contains("html")
                ? object.value("base").toString(QStringLiteral("about:blank"))
                : sdJsonStr(object.value("url"));
            if (op == "load" && object.value("intercepted").toBool()) {
                auto createBytes = SdWebApi::glib<void*(*)(const void*,size_t)>("g_bytes_new");
                auto freeBytes = SdWebApi::glib<void(*)(void*)>("g_bytes_unref");
                auto loadBytes = SdWebApi::web<void(*)(void*,void*,const char*,const char*,const char*)>("webkit_web_view_load_bytes");
                if (!createBytes || !freeBytes || !loadBytes) {
                    send(sdJsonObj({{"event","error"},{"message","WebKit intercepted document API unavailable"}}));
                    return true;
                }
                const QByteArray data = QByteArray::fromBase64(sdJsonStr(object.value("body")).toLatin1());
                const QByteArray mime = object.value("mime").toString(QStringLiteral("text/html")).toUtf8();
                const QByteArray encoding = object.value("encoding").toString(QStringLiteral("UTF-8")).toUtf8();
                const QByteArray base = programmatic.toUtf8();
                installResourceInterceptor(QUrl(programmatic).host());
                void *bytes = createBytes(data.constData(), size_t(data.size()));
                loadBytes(view, bytes, mime.constData(), encoding.constData(), base.constData());
                freeBytes(bytes);
                return true;
            }
            if (interceptScript) {
                installResourceInterceptor(QString());
            }
            if(op=="load"&&!object.value("headers").toObject().isEmpty()){
                auto requestNew=SdWebApi::web<void*(*)(const char*)>("webkit_uri_request_new");
                auto headers=SdWebApi::web<void*(*)(void*)>("webkit_uri_request_get_http_headers");
                auto replace=SdWebApi::soup<void(*)(void*,const char*,const char*)>("soup_message_headers_replace");
                auto loadRequest=SdWebApi::web<void(*)(void*,void*)>("webkit_web_view_load_request");
                auto unref=SdWebApi::object<void(*)(void*)>("g_object_unref");
                if(!requestNew||!headers||!replace||!loadRequest||!unref)return false;
                QByteArray url=programmatic.toUtf8();void *request=requestNew(url.constData());
                if(!request)return false;
                void *h=headers(request);
                if(h){
                    QJsonObject values=object.value("headers").toObject();
                    for(auto i=values.begin();i!=values.end();++i){QByteArray key=i.key().toUtf8(),value=sdJsonStr(i.value()).toUtf8();if(!key.isEmpty()&&!key.contains('\r')&&!key.contains('\n')&&!value.contains('\r')&&!value.contains('\n'))replace(h,key.constData(),value.constData());}
                }
                loadRequest(view,request);unref(request);return true;
            }
        }
        return false;
    }
    ~WebBoundary(){
        auto release=SdWebApi::object<void(*)(void*)>("g_object_unref");if(release)for(auto *item:historyIds.keys())release(item);
        auto disconnect=SdWebApi::object<unsigned(*)(void*,unsigned,unsigned,void*,void*,void*)>("g_signal_handlers_disconnect_matched");
        if(disconnect){disconnect(view,16,0,nullptr,nullptr,this);disconnect(cookieManager,16,0,nullptr,nullptr,this);}
        for(auto id:policies.keys())releasePolicy(id,true);
        for(auto id:dialogs.keys())releaseDialog(id,QJsonObject());
        for(auto id:fileChoosers.keys())releaseFileChooser(id,QJsonArray());
        auto remove=SdWebApi::web<void(*)(void*,void*)>("webkit_user_content_manager_remove_script");auto unref=SdWebApi::web<void(*)(void*)>("webkit_user_script_unref");if(script&&remove&&unref){remove(content,script);unref(script);}if(interceptScript&&remove&&unref){remove(content,interceptScript);unref(interceptScript);}
    }
};
