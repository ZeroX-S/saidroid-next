// Boot the component VM and let glibc run real pthread destructors at thread exit.
#include <jni.h>
#include <nativehelper/JniInvocation.h>
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <pthread.h>
#include <vector>

extern "C" int bionic___cxa_thread_atexit_impl(void (*)(void *), void *, void *);
extern "C" int bionic_pthread_key_create(pthread_key_t *, void (*)(void *));

struct Worker {
    JavaVM *vm;
    char scenario;
    jobject peer = nullptr;
    int calls = 0;
};

static pthread_key_t cleanup;

static void use_jni(JNIEnv *env) {
    auto s = env->NewStringUTF("attached");
    assert(s && env->GetStringLength(s) == 8 && !env->ExceptionCheck());
    env->DeleteLocalRef(s);
}

static void on_exit_pass(void *arg) {
    auto &worker = *static_cast<Worker *>(arg);
    void *env = nullptr;
    assert(worker.vm->GetEnv(&env, JNI_VERSION_1_6) == JNI_OK);
    use_jni(static_cast<JNIEnv *>(env));
    ++worker.calls;
    if ((worker.scenario == 'A' && worker.calls < 2) ||
        (worker.scenario == 'D' && worker.calls < PTHREAD_DESTRUCTOR_ITERATIONS - 1)) {
        assert(!pthread_setspecific(cleanup, arg));
        return;
    }
    assert(worker.vm->DetachCurrentThread() == JNI_OK);
    assert(worker.vm->GetEnv(&env, JNI_VERSION_1_6) == JNI_EDETACHED);
}

static void *run(void *arg) {
    auto &worker = *static_cast<Worker *>(arg);
    JNIEnv *env = nullptr;
    assert(worker.vm->AttachCurrentThread(&env, nullptr) == JNI_OK);
    use_jni(env);
    auto thread = env->FindClass("java/lang/Thread");
    auto current = env->GetStaticMethodID(thread, "currentThread", "()Ljava/lang/Thread;");
    worker.peer = env->NewGlobalRef(env->CallStaticObjectMethod(thread, current));
    assert(worker.peer && !env->ExceptionCheck());
    switch (worker.scenario) {
        case 'A':
        case 'D':
            assert(!pthread_setspecific(cleanup, arg));
            break;
        case 'B':
            assert(!bionic___cxa_thread_atexit_impl(on_exit_pass, arg, nullptr));
            break;
        case 'C':
            break;  // No cleanup registered. ART must still release the peer.
        default:
            assert(worker.vm->DetachCurrentThread() == JNI_OK);
    }
    return nullptr;
}

static void exercise(JavaVM *vm, JNIEnv *env, char scenario, int count) {
    std::vector<Worker> workers(count, Worker{vm, scenario});
    std::vector<pthread_t> threads(count);
    for (int i = 0; i < count; ++i)
        assert(!pthread_create(&threads[i], nullptr, run, &workers[i]));
    auto thread = env->FindClass("java/lang/Thread");
    auto alive = env->GetMethodID(thread, "isAlive", "()Z");
    for (int i = 0; i < count; ++i) {
        assert(!pthread_join(threads[i], nullptr));
        auto &w = workers[i];
        int expected = scenario == 'D' ? PTHREAD_DESTRUCTOR_ITERATIONS - 1 :
                       scenario == 'A' ? 2 : scenario == 'B' ? 1 : 0;
        assert(w.calls == expected);
        assert(!env->CallBooleanMethod(w.peer, alive) && !env->ExceptionCheck());
        env->DeleteGlobalRef(w.peer);
    }
}

int main(int argc, char **argv) {
    JniInvocation invocation;
    assert(invocation.Init("libart.so"));
    std::vector<JavaVMOption> opts;
    for (int i = 2; i < argc; ++i) opts.push_back({argv[i], nullptr});
    JavaVMInitArgs args{JNI_VERSION_1_6, (int)opts.size(), opts.data(), JNI_FALSE};
    JavaVM *vm;
    JNIEnv *env;
    assert(JNI_CreateJavaVM(&vm, &env, &args) == JNI_OK);
    char scenario = argv[1][0];
    auto create = scenario == 'D' ? bionic_pthread_key_create : pthread_key_create;
    assert(!create(&cleanup, on_exit_pass));
    void *art = dlopen("libart.so", RTLD_NOLOAD | RTLD_LAZY);
    assert(art);
    auto self = static_cast<pthread_key_t *>(dlsym(art, "_ZN3art6Thread17pthread_key_self_E"));
    assert(self && pthread_getspecific(*self) && *self < cleanup);
    // A different key using the same function must not replace ART's self key.
    auto cb = reinterpret_cast<void (*)(void *)>(dlsym(art, "_ZN3art6Thread18ThreadExitCallbackEPv"));
    pthread_key_t other;
    assert(cb && !pthread_key_create(&other, cb));
    fprintf(stderr, "ART_THREAD_EXIT=START|case=%c|self=%u|cleanup=%u\n", scenario, *self, cleanup);
    exercise(vm, env, scenario, scenario == 'D' ? 8 : 1);
    assert(!pthread_key_delete(other));
    dlclose(art);
    assert(!pthread_key_delete(cleanup));
    use_jni(env);
    auto system = env->FindClass("java/lang/System");
    auto gc = env->GetStaticMethodID(system, "gc", "()V");
    env->CallStaticVoidMethod(system, gc);
    assert(!env->ExceptionCheck());
    exercise(vm, env, 'E', 1);
    assert(vm->DestroyJavaVM() == JNI_OK);
    printf("ART_THREAD_EXIT=PASS|case=%c|iterations=%d|gc=ok|reattach=ok\n",
           scenario, PTHREAD_DESTRUCTOR_ITERATIONS);
}
