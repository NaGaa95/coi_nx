/* jni_fake.c -- minimal fake JNI environment (see jni_fake.h)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

#include "util.h"
#include "jni_fake.h"

#define JNI_OK 0
#define JNI_VERSION_1_6 0x00010006

typedef uint64_t juint;

enum {
  TAG_OBJECT = 0x4f424a31,
  TAG_STRING = 0x53545231,
  TAG_ID     = 0x4d494431,
};

typedef struct { uint32_t tag; char label[96]; } FakeObject;
typedef struct { uint32_t tag; char *utf; } FakeString;
typedef struct { uint32_t tag; char name[96]; char sig[96]; } FakeID;

void *jni_make_object(const char *label) {
  FakeObject *o = calloc(1, sizeof(*o));
  o->tag = TAG_OBJECT;
  strncpy(o->label, label ? label : "", sizeof(o->label) - 1);
  return o;
}

void *jni_make_string(const char *utf) {
  FakeString *s = calloc(1, sizeof(*s));
  s->tag = TAG_STRING;
  s->utf = strdup(utf ? utf : "");
  return s;
}

static const char *obj_str(void *jstr) {
  FakeString *s = jstr;
  return (s && s->tag == TAG_STRING) ? s->utf : "";
}

#define MAX_IDS 128
static FakeID id_pool[MAX_IDS];
static int id_count = 0;

static FakeID *get_id(const char *name, const char *sig) {
  for (int i = 0; i < id_count; i++)
    if (!strcmp(id_pool[i].name, name) && !strcmp(id_pool[i].sig, sig))
      return &id_pool[i];
  if (id_count >= MAX_IDS)
    return &id_pool[0];
  FakeID *id = &id_pool[id_count++];
  id->tag = TAG_ID;
  strncpy(id->name, name, sizeof(id->name) - 1);
  strncpy(id->sig, sig, sizeof(id->sig) - 1);
  return id;
}

// ---------------------------------------------------------------------------
// outbound static-method dispatch by Java method name
// ---------------------------------------------------------------------------

static void *call_object(const char *name) {
  if (!strcmp(name, "getObbPath")) {
    // the engine fopen()s exactly this path for its data archive -> the .obb
    return jni_make_string(find_obb());
  }
  if (!strcmp(name, "getApkPath"))         return jni_make_string(".");
  if (!strcmp(name, "getThePackageName"))  return jni_make_string("com.sega.ssa.COI");
  if (!strcmp(name, "getVersionName"))     return jni_make_string("1.4.5");
  if (!strcmp(name, "getDeviceLanguage"))  return jni_make_string("en");
  debugPrintf("JNI: CallStaticObjectMethod(%s) -> null\n", name);
  return NULL;
}

static juint call_boolean(const char *name) {
  // isFireTV selects the engine's TV/console input mode: physical gamepad
  // buttons + sticks instead of on-screen touch controls. Report true.
  if (!strcmp(name, "isFireTV")) {
    debugPrintf("JNI: CallStaticBooleanMethod(isFireTV) -> true (gamepad/TV mode)\n");
    return 1;
  }
  // everything else false. Don't log isHeadSetConnected: polled every frame.
  if (strcmp(name, "isHeadSetConnected") != 0)
    debugPrintf("JNI: CallStaticBooleanMethod(%s) -> false\n", name);
  return 0;
}

static juint call_int(const char *name) {
  debugPrintf("JNI: CallStaticIntMethod(%s) -> 0\n", name);
  return 0;
}

static void call_void(const char *name) {
  debugPrintf("JNI: CallStaticVoidMethod(%s) ignored\n", name);
}

// ---------------------------------------------------------------------------
// JNIEnv function table
// ---------------------------------------------------------------------------

static juint j_GetVersion(void *env) { (void)env; return JNI_VERSION_1_6; }
static void *j_FindClass(void *env, const char *name) {
  (void)env;
  debugPrintf("JNI: FindClass(%s)\n", name);
  return jni_make_object(name);
}
static void *j_GetMethodID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; (void)cls; return get_id(name, sig);
}
static void *j_GetObjectClass(void *env, void *obj) { (void)env; (void)obj; return jni_make_object("class"); }
static void *j_ret_obj(void *env, void *a) { (void)env; return a; } // NewGlobalRef/NewLocalRef
static void  j_void2(void *env, void *a) { (void)env; (void)a; }

static void *j_CallObjectMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env; (void)obj; (void)va; return call_object(id->name); }
static void *j_CallObjectMethod(void *env, void *obj, FakeID *id, ...) { (void)env; (void)obj; return call_object(id->name); }
static juint j_CallBooleanMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env; (void)obj; (void)va; return call_boolean(id->name); }
static juint j_CallBooleanMethod(void *env, void *obj, FakeID *id, ...) { (void)env; (void)obj; return call_boolean(id->name); }
static juint j_CallIntMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env; (void)obj; (void)va; return call_int(id->name); }
static juint j_CallIntMethod(void *env, void *obj, FakeID *id, ...) { (void)env; (void)obj; return call_int(id->name); }
static void  j_CallVoidMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env; (void)obj; (void)va; call_void(id->name); }
static void  j_CallVoidMethod(void *env, void *obj, FakeID *id, ...) { (void)env; (void)obj; call_void(id->name); }

static void *j_NewStringUTF(void *env, const char *utf) { (void)env; return jni_make_string(utf); }
static const char *j_GetStringUTFChars(void *env, void *jstr, uint8_t *is_copy) {
  (void)env; if (is_copy) *is_copy = 0; return obj_str(jstr);
}
static void j_ReleaseStringUTFChars(void *env, void *jstr, const char *utf) { (void)env; (void)jstr; (void)utf; }
static juint j_GetStringUTFLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }

static juint j_RegisterNatives(void *env, void *cls, void *methods, int n) {
  (void)env; (void)cls; (void)methods;
  debugPrintf("JNI: RegisterNatives(%d) ignored\n", n); return 0;
}
static juint j_ExceptionCheck(void *env) { (void)env; return 0; }
static void *j_ExceptionOccurred(void *env) { (void)env; return NULL; }
static void  j_void1(void *env) { (void)env; }
static juint j_unimplemented(void) { debugPrintf("JNI: unimplemented slot\n"); return 0; }

static void *env_table[233];
static void **env_table_ptr = env_table;
void *fake_env = &env_table_ptr;

static juint vm_GetEnv(void *vm, void **env, int version) { (void)vm; (void)version; if (env) *env = fake_env; return JNI_OK; }
static juint vm_AttachCurrentThread(void *vm, void **env, void *args) { (void)vm; (void)args; if (env) *env = fake_env; return JNI_OK; }
static juint vm_DetachCurrentThread(void *vm) { (void)vm; return JNI_OK; }
static juint vm_DestroyJavaVM(void *vm) { (void)vm; return JNI_OK; }

static void *vm_table[8];
static void **vm_table_ptr = vm_table;
void *fake_vm = &vm_table_ptr;

void jni_init(void) {
  for (int i = 0; i < 233; i++)
    env_table[i] = (void *)j_unimplemented;

  env_table[4]   = (void *)j_GetVersion;
  env_table[6]   = (void *)j_FindClass;
  env_table[15]  = (void *)j_ExceptionOccurred;
  env_table[16]  = (void *)j_void1; // ExceptionDescribe
  env_table[17]  = (void *)j_void1; // ExceptionClear
  env_table[21]  = (void *)j_ret_obj; // NewGlobalRef
  env_table[22]  = (void *)j_void2;   // DeleteGlobalRef
  env_table[23]  = (void *)j_void2;   // DeleteLocalRef
  env_table[25]  = (void *)j_ret_obj; // NewLocalRef
  env_table[31]  = (void *)j_GetObjectClass;
  env_table[33]  = (void *)j_GetMethodID;
  env_table[34]  = (void *)j_CallObjectMethod;
  env_table[35]  = (void *)j_CallObjectMethodV;
  env_table[37]  = (void *)j_CallBooleanMethod;
  env_table[38]  = (void *)j_CallBooleanMethodV;
  env_table[49]  = (void *)j_CallIntMethod;
  env_table[50]  = (void *)j_CallIntMethodV;
  env_table[61]  = (void *)j_CallVoidMethod;
  env_table[62]  = (void *)j_CallVoidMethodV;
  env_table[113] = (void *)j_GetMethodID; // GetStaticMethodID
  env_table[114] = (void *)j_CallObjectMethod;  // CallStaticObjectMethod
  env_table[115] = (void *)j_CallObjectMethodV;
  env_table[117] = (void *)j_CallBooleanMethod; // CallStaticBooleanMethod
  env_table[118] = (void *)j_CallBooleanMethodV;
  env_table[119] = (void *)j_CallIntMethod;     // CallStaticByteMethod (reuse)
  env_table[125] = (void *)j_CallIntMethod;     // CallStaticIntMethod
  env_table[126] = (void *)j_CallIntMethodV;
  env_table[141] = (void *)j_CallVoidMethod;    // CallStaticVoidMethod
  env_table[142] = (void *)j_CallVoidMethodV;
  env_table[144] = (void *)j_GetMethodID; // GetStaticFieldID
  env_table[167] = (void *)j_NewStringUTF;
  env_table[168] = (void *)j_GetStringUTFLength;
  env_table[169] = (void *)j_GetStringUTFChars;
  env_table[170] = (void *)j_ReleaseStringUTFChars;
  env_table[215] = (void *)j_RegisterNatives;
  env_table[228] = (void *)j_ExceptionCheck;

  vm_table[3] = (void *)vm_DestroyJavaVM;
  vm_table[4] = (void *)vm_AttachCurrentThread;
  vm_table[5] = (void *)vm_DetachCurrentThread;
  vm_table[6] = (void *)vm_GetEnv;
  vm_table[7] = (void *)vm_AttachCurrentThread; // AttachCurrentThreadAsDaemon

  debugPrintf("JNI: fake environment initialized (env=%p vm=%p)\n", fake_env, fake_vm);
}
