// SPDX-License-Identifier: GPL-3.0-only
plugins {
    id("com.android.application") version "8.5.2"
    id("org.jetbrains.kotlin.android") version "1.9.23"
}

val metadataAssets = layout.buildDirectory.dir("generated/metadataAssets")
val copyMetadataAssets by tasks.registering(Sync::class) {
    from(rootProject.file("../../LICENSE"), rootProject.file("../../THIRD_PARTY_NOTICES.md"))
    from(rootProject.file("../scrcpy/SCRCPY_SERVER_PIN.txt"))
    into(metadataAssets)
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
    namespace = "org.lumeworkspace.box"
    compileSdk = 35
    ndkVersion = "26.3.11579264"
    defaultConfig {
        applicationId = "org.lumeworkspace.box"
        minSdk = 28
        targetSdk = 35
        versionCode = lumeVersionName?.let(::lumeVersionCode) ?: 13
        versionName = lumeVersionName ?: "0.5.0"
        ndk.abiFilters.add("arm64-v8a")
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
    sourceSets["main"].apply {
        java.srcDirs("../java", "../../../rtc/android/java")
        jniLibs.srcDir(layout.buildDirectory.dir("generated/lumeNative/jniLibs"))
        assets.srcDir(metadataAssets)
    }
    packaging {
        jniLibs {
            // Android extracts the PIEs into the read-only, executable native library directory.
            useLegacyPackaging = true
            keepDebugSymbols.add("**/liblumehub.so")
            keepDebugSymbols.add("**/liblumeairplay.so")
            keepDebugSymbols.add("**/liblumescrcpy.so")
        }
    }
}

dependencies {
    testImplementation("junit:junit:4.13.2")
}

tasks.named("preBuild").configure {
    dependsOn(copyMetadataAssets)
}
