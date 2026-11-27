/* Link-time ABI stub for libnativehelper.so when building saildroid-host
 * outside an installed ART sysroot. At runtime, saildroid-host resolves
 * libnativehelper.so via RPATH (/home/art/lib) from the installed runtime. */
#include "jni.h"
#include "nativehelper/JniInvocation.h"

JniInvocation* JniInvocation::jni_invocation_ = nullptr;

JniInvocation::JniInvocation()
    : handle_(nullptr),
      JNI_GetDefaultJavaVMInitArgs_(nullptr),
      JNI_CreateJavaVM_(nullptr),
      JNI_GetCreatedJavaVMs_(nullptr) {}

JniInvocation::~JniInvocation() {}

bool JniInvocation::Init(const char*) { return false; }

const char* JniInvocation::GetLibrary(const char* library, char*) {
  return library ? library : "libart.so";
}

extern "C" {

jint JNI_GetDefaultJavaVMInitArgs(void*) { return JNI_ERR; }

jint JNI_CreateJavaVM(JavaVM**, JNIEnv**, void*) { return JNI_ERR; }

jint JNI_GetCreatedJavaVMs(JavaVM**, jsize, jsize*) { return JNI_ERR; }

}  // extern "C"
