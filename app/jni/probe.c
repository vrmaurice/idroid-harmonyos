// SPDX-License-Identifier: GPL-3.0-or-later
// The declared-process probe (Probe.java): the calling process becomes another program in place,
// as a guest started in one of the app's own processes would have to.
#include <errno.h>
#include <jni.h>
#include <unistd.h>

JNIEXPORT jint JNICALL Java_dev_idroid_panel_Probe_execInPlace(JNIEnv* env, jclass cls, jstring jpath, jstring jarg) {
  (void)cls;
  const char* path = (*env)->GetStringUTFChars(env, jpath, NULL);
  const char* arg = (*env)->GetStringUTFChars(env, jarg, NULL);
  execl(path, path, arg, (char*)NULL);
  return errno;  // only when exec failed
}
