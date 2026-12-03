#! /bin/sh

export NDK_PATH="/opt/android-sdk/ndk/30.0.16248370"
cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$NDK_PATH/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-29" -S ..

