// SPDX-License-Identifier: GPL-3.0-only
plugins {
    id("com.android.application") version "8.5.2"
    id("org.jetbrains.kotlin.android") version "1.9.23"
}

val licenseAssets = layout.buildDirectory.dir("generated/licenseAssets")
val copyLicenseAssets by tasks.registering(Sync::class) {
    from(rootProject.file("../../LICENSE"), rootProject.file("../../THIRD_PARTY_NOTICES.md"))
    into(licenseAssets)
}

android {
    namespace = "org.lumeworkspace.box"
    compileSdk = 34
    ndkVersion = "26.3.11579264"
    defaultConfig {
        applicationId = "org.lumeworkspace.box"
        minSdk = 28
        targetSdk = 34
        versionCode = 12
        versionName = "0.4.7"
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
        assets.srcDir(licenseAssets)
    }
    packaging {
        jniLibs {
            // Android extracts the Hub PIE into the read-only, executable native library directory.
            useLegacyPackaging = true
            keepDebugSymbols.add("**/liblumehub.so")
            keepDebugSymbols.add("**/liblumeairplay.so")
        }
    }
}

dependencies {
    testImplementation("junit:junit:4.13.2")
}

tasks.named("preBuild").configure {
    dependsOn(copyLicenseAssets)
}
