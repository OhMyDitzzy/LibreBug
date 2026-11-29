/*
 * Copyright (C) 2026 OhMyDitzzy & LibreBug contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of LibreBug.
 *
 * LibreBug is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * LibreBug is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with LibreBug. If not, see <https://www.gnu.org/licenses/>.
 */

#include "core/native_runtime.hpp"

#include <jni.h>

namespace {

jint checkRuntime(JNIEnv*, jobject) noexcept {
    return librebug::checkUsbRuntime();
}

jstring usbVersion(JNIEnv* env, jobject) noexcept {
    char version[32];
    librebug::usbLibraryVersion(version, sizeof(version));
    return env->NewStringUTF(version);
}

}

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        return JNI_ERR;
    }
    jclass bridge = env->FindClass("com/ditzzy/librebug/nativebridge/NativeBridge");
    if (bridge == nullptr) {
        return JNI_ERR;
    }
    const JNINativeMethod methods[] = {
        {"nativeCheckRuntime", "()I", reinterpret_cast<void*>(checkRuntime)},
        {"nativeUsbVersion", "()Ljava/lang/String;", reinterpret_cast<void*>(usbVersion)},
    };
    const jint result = env->RegisterNatives(bridge, methods, 2);
    env->DeleteLocalRef(bridge);
    return result == JNI_OK ? JNI_VERSION_1_6 : JNI_ERR;
}
