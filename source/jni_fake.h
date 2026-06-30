/* jni_fake.h -- minimal fake JNI environment for Castle of Illusion
 *
 * The engine is a NativeActivity, but JNI_OnLoad still caches the JavaVM and
 * the ViewerActivity class, and the engine makes a handful of outbound static
 * calls (getObbPath, getApkPath, package/version, isFireTV...). We emulate
 * just enough of a JavaVM/JNIEnv for those to resolve and return sane values.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __JNI_FAKE_H__
#define __JNI_FAKE_H__

extern void *fake_vm;  // JavaVM *
extern void *fake_env; // JNIEnv *

void jni_init(void);

void *jni_make_string(const char *utf);

#endif
