#pragma once
#include "rt.h"

namespace rt {
// A backend supplies real implementations for JNIEnv slots (Android build).
struct JniBackend {
    virtual ~JniBackend() = default;
    virtual HleFn env_fn(int slot) = 0;
    virtual bool env_deferred(int slot) = 0;
    virtual void attach_thread() {}
    virtual void detach_thread() {}
};
struct GuestJni {
    u32 vm = 0, vm_table = 0;     // guest JavaVM*
    u32 env = 0, env_table = 0;   // guest JNIEnv*
    JniBackend* backend = nullptr;
};
extern GuestJni g_jni;
void build_guest_jni(JniBackend* backend);
int jni_slot(const char* name);
const char* jni_slot_name(int slot);
}  // namespace rt
