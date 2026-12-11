#include "mobile_runtime_contract.h"

#include <jni.h>
#include <stdio.h>

JNIEXPORT jstring JNICALL Java_org_ffmpegdownloader_smoke_RuntimeSmoke_nativeAbi(JNIEnv *env, jclass type)
{
    (void)type;
#if defined(__aarch64__)
    const char *abi = "arm64-v8a";
#elif defined(__arm__)
    const char *abi = "armeabi-v7a";
#elif defined(__x86_64__)
    const char *abi = "x86_64";
#elif defined(__i386__)
    const char *abi = "x86";
#else
#error Unknown Android ABI
#endif
    return (*env)->NewStringUTF(env, abi);
}

JNIEXPORT jboolean JNICALL Java_org_ffmpegdownloader_smoke_RuntimeSmoke_runNative(
    JNIEnv *env, jclass type, jstring runtime, jstring input, jstring output, jstring diagnostics)
{
    (void)type;
    const jstring arguments[] = {runtime, input, output, diagnostics};
    const char *paths[sizeof(arguments) / sizeof(*arguments)] = {0};
    size_t count = 0;
    while (count < sizeof(paths) / sizeof(*paths)) {
        paths[count] = (*env)->GetStringUTFChars(env, arguments[count], NULL);
        if (paths[count] == NULL) {
            break;
        }
        ++count;
    }
    bool ok = false;
    if (count == sizeof(paths) / sizeof(*paths) && freopen(paths[3], "w", stderr) != NULL) {
        ok = fmd_mobile_runtime_contract(paths[0], paths[1], paths[2]);
        (void)fflush(stderr);
    }
    while (count != 0) {
        --count;
        (*env)->ReleaseStringUTFChars(env, arguments[count], paths[count]);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}
