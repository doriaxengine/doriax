// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef AndroidPlugins_H_
#define AndroidPlugins_H_

#include <jni.h>

// Finds the PluginManager of the activity, which holds the plugins the export compiled in
void setupPluginsJNI(JNIEnv* env, jobject activity, jclass activityClass);
void releasePluginsJNI(JNIEnv* env);

#endif /* AndroidPlugins_H_ */
