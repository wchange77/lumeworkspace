// SPDX-License-Identifier: GPL-3.0-only
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// The release build passes -PlumeVersionName=major.minor.patch; the version code follows from it.
val lumeVersionName = providers.gradleProperty("lumeVersionName").orNull
fun lumeVersionCode(name: String): Int {
    val (major, minor, patch) = name.split(".").map(String::toInt)
    // Two digits each for minor and patch: beyond that 0.5.100 would equal 0.6.0.
    require(minor in 0..99 && patch in 0..99) { "lumeVersionName $name: minor and patch must be 0..99" }
    return major * 10000 + minor * 100 + patch
}

android {
    namespace = "org.lumeworkspace.cast"
    compileSdk = 35

    val configuredNdk = providers.gradleProperty("lumeNdkVersion").orNull
        ?: System.getenv("ANDROID_NDK_VERSION")
    if (!configuredNdk.isNullOrBlank()) {
        ndkVersion = configuredNdk
    }

    defaultConfig {
        applicationId = "org.lumeworkspace.cast"
        minSdk = 33
        targetSdk = 35
        versionCode = lumeVersionName?.let(::lumeVersionCode) ?: 500
        versionName = lumeVersionName ?: "0.5.0"

        ndk {
            abiFilters += listOf("arm64-v8a", "armeabi-v7a")
        }

        externalNativeBuild {
            cmake {
                arguments += listOf("-DANDROID_PLATFORM=android-33")
            }
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
        }
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
            )
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            val configuredCmake = providers.gradleProperty("lumeCmakeVersion").orNull
                ?: System.getenv("ANDROID_CMAKE_VERSION")
            if (!configuredCmake.isNullOrBlank()) {
                version = configuredCmake
            }
        }
    }

    packaging {
        jniLibs {
            // Uncompressed 16 KB page-aligned native libraries for Android 15+ devices.
            useLegacyPackaging = false
        }
    }

    buildFeatures {
        aidl = false
        buildConfig = false
        renderScript = false
        resValues = false
        shaders = false
    }

    testOptions {
        unitTests.isReturnDefaultValues = true
        unitTests.all { test ->
            val hostJniDir = providers.gradleProperty("lumeHostJniDir").orNull
            if (!hostJniDir.isNullOrBlank()) {
                test.systemProperty("java.library.path", hostJniDir)
            }
            val requireNative = providers.gradleProperty("lumeRequireNativeJni").orNull
            if (requireNative == "true") {
                test.systemProperty("lume.requireNativeJni", "true")
            }
            val lumehubBin = providers.gradleProperty("lumeLumehubBin").orNull
            if (!lumehubBin.isNullOrBlank()) {
                test.systemProperty("lume.lumehubBin", lumehubBin)
            }
        }
    }
}

dependencies {
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.json:json:20240303")
}
