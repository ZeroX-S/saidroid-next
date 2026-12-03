#include <jni.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
int sd_runtime_control_start(const char *,int(*)(void),int(*)(void),int(*)(const char *),int(*)(void));
void sd_runtime_control_stop(void);
void sd_runtime_control_set_trim(int(*)(int));
void sd_runtime_control_set_event(int(*)(const char *));
static JavaVM *runtime_vm;
static jclass runtime_class;
static jmethodID close_method;
static jclass diagnostics;
static jmethodID dump_method;
static jmethodID trim_method;
static jmethodID host_event_method;
static char *endpoint;
static int awake(void){return 1;}
static jstring jstring_from_utf8(JNIEnv *env, const char *utf8) {
    if (!env || !utf8) return NULL;
    jsize len = (jsize)strlen(utf8);
    jbyteArray bytes = (*env)->NewByteArray(env, len);
    if (!bytes) return NULL;
    if (len > 0) (*env)->SetByteArrayRegion(env, bytes, 0, len, (const jbyte *)utf8);
    jclass str_cls = (*env)->FindClass(env, "java/lang/String");
    jmethodID ctor = str_cls ? (*env)->GetMethodID(env, str_cls, "<init>", "([BLjava/lang/String;)V") : NULL;
    jstring cs = (*env)->NewStringUTF(env, "UTF-8");
    jstring result = (str_cls && ctor && cs) ? (jstring)(*env)->NewObject(env, str_cls, ctor, bytes, cs) : NULL;
    if (cs) (*env)->DeleteLocalRef(env, cs);
    if (str_cls) (*env)->DeleteLocalRef(env, str_cls);
    (*env)->DeleteLocalRef(env, bytes);
    return result;
}
static int event_runtime(const char *payload){
    if(!host_event_method||!payload)return 0;
    JNIEnv *env=NULL;if((*runtime_vm)->AttachCurrentThreadAsDaemon(runtime_vm,(void**)&env,NULL)!=JNI_OK)return 0;
    jstring value=jstring_from_utf8(env,payload);
    int success=0;
    if(value){
        (*env)->CallStaticVoidMethod(env,diagnostics,host_event_method,value);
        success=!(*env)->ExceptionCheck(env);
        if(!success){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
        (*env)->DeleteLocalRef(env,value);
    }
    (*runtime_vm)->DetachCurrentThread(runtime_vm);return success;
}
static int trim_runtime(int level){
    if(!trim_method)return 0;
    JNIEnv *env=NULL;if((*runtime_vm)->AttachCurrentThreadAsDaemon(runtime_vm,(void**)&env,NULL)!=JNI_OK)return 0;
    (*env)->CallStaticVoidMethod(env,diagnostics,trim_method,(jint)level);int success=!(*env)->ExceptionCheck(env);
    if(!success){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
    (*runtime_vm)->DetachCurrentThread(runtime_vm);return success;
}
static int dump_runtime(void){
    JNIEnv *env=NULL;if((*runtime_vm)->AttachCurrentThreadAsDaemon(runtime_vm,(void**)&env,NULL)!=JNI_OK)return 0;
    (*env)->CallStaticVoidMethod(env,diagnostics,dump_method);int success=!(*env)->ExceptionCheck(env);
    if(!success){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
    (*runtime_vm)->DetachCurrentThread(runtime_vm);return success;
}
static int close_runtime(void){
    JNIEnv *env=NULL;
    if((*runtime_vm)->AttachCurrentThreadAsDaemon(runtime_vm,(void**)&env,NULL)!=JNI_OK)return 0;
    // Unlinking marks the close request for the supervisor's cleanup deadline.
    if(endpoint)unlink(endpoint);
    (*env)->CallStaticVoidMethod(env,runtime_class,close_method);
    int success=!(*env)->ExceptionCheck(env);
    if(!success){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
    (*runtime_vm)->DetachCurrentThread(runtime_vm);return success;
}
JNIEXPORT void JNICALL Java_SdRuntimeControl_nativeStart(JNIEnv *env,jclass type,jstring path){
    (*env)->GetJavaVM(env,&runtime_vm);runtime_class=(*env)->NewGlobalRef(env,type);close_method=(*env)->GetStaticMethodID(env,type,"onCloseRequested","()V");if(!close_method)return;
    diagnostics=(*env)->NewGlobalRef(env,(*env)->FindClass(env,"SdRuntimeDiagnostics"));dump_method=(*env)->GetStaticMethodID(env,diagnostics,"dumpThreads","()V");if(!dump_method)return;
    trim_method=(*env)->GetStaticMethodID(env,diagnostics,"trimMemory","(I)V");if((*env)->ExceptionCheck(env))(*env)->ExceptionClear(env);
    host_event_method=(*env)->GetStaticMethodID(env,diagnostics,"onHostEvent","(Ljava/lang/String;)V");if((*env)->ExceptionCheck(env))(*env)->ExceptionClear(env);
    sd_runtime_control_set_trim(trim_runtime);
    sd_runtime_control_set_event(event_runtime);
    const char *text=(*env)->GetStringUTFChars(env,path,NULL);if(!text)return;endpoint=strdup(text);(*env)->ReleaseStringUTFChars(env,path,text);
    if(!endpoint||sd_runtime_control_start(endpoint,awake,close_runtime,NULL,dump_runtime)<0)(*env)->ThrowNew(env,(*env)->FindClass(env,"java/lang/IllegalStateException"),"Runtime close endpoint unavailable");
}
JNIEXPORT void JNICALL Java_SdRuntimeControl_nativeStop(JNIEnv *env,jclass type){
    (void)env;(void)type;
    sd_runtime_control_stop();
}
