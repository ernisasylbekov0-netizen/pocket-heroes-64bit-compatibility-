// Host JNI bridge: forwards the guest's JNIEnv calls to the real JVM.
#pragma once
#include "rt.h"
#include "jni_guest.h"
#include <jni.h>

namespace rt {
extern JavaVM* g_vm;
JNIEnv* host_env();                 // current thread's JNIEnv (attaches if needed)

// object handles visible to the guest
u32 to_guest(jobject o, bool global = false);   // records locals in the current native frame
jobject to_host(u32 h);

// Scope for a Java->guest native call: binds env, creates the thread's Cpu,
// and releases the frame's local handles on exit.
struct NativeScope {
    explicit NativeScope(JNIEnv* e);
    ~NativeScope();
    Cpu* cpu;
    u32 obj(jobject o) { return to_guest(o); }
    jobject ret_obj(u32 h);
};
Cpu* thread_cpu();

JniBackend* host_jni_backend();
}  // namespace rt
