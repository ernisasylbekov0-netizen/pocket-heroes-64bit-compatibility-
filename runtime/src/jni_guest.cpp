// Guest-visible JavaVM / JNIEnv. Function tables live in guest memory and point
// at HLE thunks. Object references crossing into the guest are 32-bit handles.
#include "rt.h"
#include "jni_guest.h"
#include <map>
#include <atomic>

namespace rt {

static const char* kEnvNames[] = {
    "reserved0", "reserved1", "reserved2", "reserved3", "GetVersion", "DefineClass", "FindClass",
    "FromReflectedMethod", "FromReflectedField", "ToReflectedMethod", "GetSuperclass", "IsAssignableFrom",
    "ToReflectedField", "Throw", "ThrowNew", "ExceptionOccurred", "ExceptionDescribe", "ExceptionClear",
    "FatalError", "PushLocalFrame", "PopLocalFrame", "NewGlobalRef", "DeleteGlobalRef", "DeleteLocalRef",
    "IsSameObject", "NewLocalRef", "EnsureLocalCapacity", "AllocObject", "NewObject", "NewObjectV",
    "NewObjectA", "GetObjectClass", "IsInstanceOf", "GetMethodID",
    "CallObjectMethod", "CallObjectMethodV", "CallObjectMethodA", "CallBooleanMethod", "CallBooleanMethodV",
    "CallBooleanMethodA", "CallByteMethod", "CallByteMethodV", "CallByteMethodA", "CallCharMethod",
    "CallCharMethodV", "CallCharMethodA", "CallShortMethod", "CallShortMethodV", "CallShortMethodA",
    "CallIntMethod", "CallIntMethodV", "CallIntMethodA", "CallLongMethod", "CallLongMethodV", "CallLongMethodA",
    "CallFloatMethod", "CallFloatMethodV", "CallFloatMethodA", "CallDoubleMethod", "CallDoubleMethodV",
    "CallDoubleMethodA", "CallVoidMethod", "CallVoidMethodV", "CallVoidMethodA",
    "CallNonvirtualObjectMethod", "CallNonvirtualObjectMethodV", "CallNonvirtualObjectMethodA",
    "CallNonvirtualBooleanMethod", "CallNonvirtualBooleanMethodV", "CallNonvirtualBooleanMethodA",
    "CallNonvirtualByteMethod", "CallNonvirtualByteMethodV", "CallNonvirtualByteMethodA",
    "CallNonvirtualCharMethod", "CallNonvirtualCharMethodV", "CallNonvirtualCharMethodA",
    "CallNonvirtualShortMethod", "CallNonvirtualShortMethodV", "CallNonvirtualShortMethodA",
    "CallNonvirtualIntMethod", "CallNonvirtualIntMethodV", "CallNonvirtualIntMethodA",
    "CallNonvirtualLongMethod", "CallNonvirtualLongMethodV", "CallNonvirtualLongMethodA",
    "CallNonvirtualFloatMethod", "CallNonvirtualFloatMethodV", "CallNonvirtualFloatMethodA",
    "CallNonvirtualDoubleMethod", "CallNonvirtualDoubleMethodV", "CallNonvirtualDoubleMethodA",
    "CallNonvirtualVoidMethod", "CallNonvirtualVoidMethodV", "CallNonvirtualVoidMethodA",
    "GetFieldID", "GetObjectField", "GetBooleanField", "GetByteField", "GetCharField", "GetShortField",
    "GetIntField", "GetLongField", "GetFloatField", "GetDoubleField", "SetObjectField", "SetBooleanField",
    "SetByteField", "SetCharField", "SetShortField", "SetIntField", "SetLongField", "SetFloatField",
    "SetDoubleField", "GetStaticMethodID",
    "CallStaticObjectMethod", "CallStaticObjectMethodV", "CallStaticObjectMethodA", "CallStaticBooleanMethod",
    "CallStaticBooleanMethodV", "CallStaticBooleanMethodA", "CallStaticByteMethod", "CallStaticByteMethodV",
    "CallStaticByteMethodA", "CallStaticCharMethod", "CallStaticCharMethodV", "CallStaticCharMethodA",
    "CallStaticShortMethod", "CallStaticShortMethodV", "CallStaticShortMethodA", "CallStaticIntMethod",
    "CallStaticIntMethodV", "CallStaticIntMethodA", "CallStaticLongMethod", "CallStaticLongMethodV",
    "CallStaticLongMethodA", "CallStaticFloatMethod", "CallStaticFloatMethodV", "CallStaticFloatMethodA",
    "CallStaticDoubleMethod", "CallStaticDoubleMethodV", "CallStaticDoubleMethodA", "CallStaticVoidMethod",
    "CallStaticVoidMethodV", "CallStaticVoidMethodA",
    "GetStaticFieldID", "GetStaticObjectField", "GetStaticBooleanField", "GetStaticByteField",
    "GetStaticCharField", "GetStaticShortField", "GetStaticIntField", "GetStaticLongField",
    "GetStaticFloatField", "GetStaticDoubleField", "SetStaticObjectField", "SetStaticBooleanField",
    "SetStaticByteField", "SetStaticCharField", "SetStaticShortField", "SetStaticIntField",
    "SetStaticLongField", "SetStaticFloatField", "SetStaticDoubleField",
    "NewString", "GetStringLength", "GetStringChars", "ReleaseStringChars", "NewStringUTF",
    "GetStringUTFLength", "GetStringUTFChars", "ReleaseStringUTFChars", "GetArrayLength", "NewObjectArray",
    "GetObjectArrayElement", "SetObjectArrayElement", "NewBooleanArray", "NewByteArray", "NewCharArray",
    "NewShortArray", "NewIntArray", "NewLongArray", "NewFloatArray", "NewDoubleArray",
    "GetBooleanArrayElements", "GetByteArrayElements", "GetCharArrayElements", "GetShortArrayElements",
    "GetIntArrayElements", "GetLongArrayElements", "GetFloatArrayElements", "GetDoubleArrayElements",
    "ReleaseBooleanArrayElements", "ReleaseByteArrayElements", "ReleaseCharArrayElements",
    "ReleaseShortArrayElements", "ReleaseIntArrayElements", "ReleaseLongArrayElements",
    "ReleaseFloatArrayElements", "ReleaseDoubleArrayElements",
    "GetBooleanArrayRegion", "GetByteArrayRegion", "GetCharArrayRegion", "GetShortArrayRegion",
    "GetIntArrayRegion", "GetLongArrayRegion", "GetFloatArrayRegion", "GetDoubleArrayRegion",
    "SetBooleanArrayRegion", "SetByteArrayRegion", "SetCharArrayRegion", "SetShortArrayRegion",
    "SetIntArrayRegion", "SetLongArrayRegion", "SetFloatArrayRegion", "SetDoubleArrayRegion",
    "RegisterNatives", "UnregisterNatives", "MonitorEnter", "MonitorExit", "GetJavaVM",
    "GetStringRegion", "GetStringUTFRegion", "GetPrimitiveArrayCritical", "ReleasePrimitiveArrayCritical",
    "GetStringCritical", "ReleaseStringCritical", "NewWeakGlobalRef", "DeleteWeakGlobalRef",
    "ExceptionCheck", "NewDirectByteBuffer", "GetDirectBufferAddress", "GetDirectBufferCapacity",
    "GetObjectRefType"};
static_assert(sizeof(kEnvNames) / sizeof(kEnvNames[0]) == 233, "JNIEnv table must have 233 slots");

static const char* kVmNames[] = {"reserved0", "reserved1", "reserved2", "DestroyJavaVM",
                                 "AttachCurrentThread", "DetachCurrentThread", "GetEnv",
                                 "AttachCurrentThreadAsDaemon"};

GuestJni g_jni;

const char* jni_slot_name(int slot) { return (slot >= 0 && slot < 233) ? kEnvNames[slot] : "?"; }
int jni_slot(const char* name) {
    for (int i = 0; i < 233; i++) if (!strcmp(kEnvNames[i], name)) return i;
    return -1;
}

// Default backend: log every call, return 0/handles. Used by the host test and
// for any slot the Android backend does not override.
void build_guest_jni(JniBackend* backend) {
    g_jni.backend = backend;
    // JNIEnv: guest struct = pointer to function table
    g_jni.env_table = mem.data_alloc(233 * 4, 8);
    g_jni.env = mem.data_alloc(8, 8);
    mem.w32(g_jni.env, g_jni.env_table);
    for (int i = 0; i < 233; i++) {
        std::string nm = std::string("JNIEnv::") + kEnvNames[i];
        int slot = i;
        HleFn fn = backend ? backend->env_fn(slot) : HleFn{};
        bool deferred = backend ? backend->env_deferred(slot) : false;
        if (!fn) fn = [nm](Cpu&, Args& a) {
            static std::map<std::string, int> seen;
            if (seen[nm]++ < 3) log("JNI stub %s", nm.c_str());
            a.ret(0);
        };
        mem.w32(g_jni.env_table + 4 * i, reg.add(nm, fn, deferred));
    }
    // JavaVM
    g_jni.vm_table = mem.data_alloc(8 * 4, 8);
    g_jni.vm = mem.data_alloc(8, 8);
    mem.w32(g_jni.vm, g_jni.vm_table);
    for (int i = 0; i < 8; i++) {
        std::string nm = std::string("JavaVM::") + kVmNames[i];
        HleFn fn;
        if (i == 6 /*GetEnv*/ || i == 4 || i == 7 /*Attach*/) {
            fn = [](Cpu&, Args& a) { a.u(); u32 penv = a.u(); if (g_jni.backend) g_jni.backend->attach_thread(); if (penv) mem.w32(penv, g_jni.env); a.ret(0); };
        } else if (i == 5 /*DetachCurrentThread*/) {
            fn = [](Cpu&, Args& a) { if (g_jni.backend) g_jni.backend->detach_thread(); a.ret(0); };
        } else {
            fn = [nm](Cpu&, Args& a) { log("JavaVM stub %s", nm.c_str()); a.ret(0); };
        }
        mem.w32(g_jni.vm_table + 4 * i, reg.add(nm, fn));
    }
    log("guest JNI ready: JavaVM=%08x JNIEnv=%08x", g_jni.vm, g_jni.env);
}
}  // namespace rt
