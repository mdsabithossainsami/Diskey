plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.plugin.compose")
}

android {
    namespace = "com.nvmefs.app"
    compileSdk { version = release(37) { minorApiLevel = 0 } }
    ndkVersion = "28.2.13676358"

    defaultConfig {
        applicationId = "com.nvmefs.app"
        minSdk = 29
        targetSdk = 36
        versionCode = 5
        versionName = "4.0"
        ndk { abiFilters += "arm64-v8a" }
        externalNativeBuild { cmake { arguments += "-DANDROID_STL=c++_static" } }
    }
    externalNativeBuild {
        cmake {
            path = file("../native/CMakeLists.txt")
            version = "3.31.6"
        }
    }
    buildTypes {
        debug {
            ndk { abiFilters += "x86_64" }  // for the emulator
            externalNativeBuild { cmake { arguments += listOf("-DCMAKE_CXX_FLAGS_DEBUG=-O2", "-DCMAKE_C_FLAGS_DEBUG=-O2") } }
        }
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
            // Personal sideload build; use a private key before distributing.
            signingConfig = signingConfigs.getByName("debug")
        }
    }
    buildFeatures { compose = true }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

dependencies {
    implementation(platform("androidx.compose:compose-bom:2026.09.00"))
    implementation("androidx.compose.material3:material3")
    implementation("androidx.activity:activity-compose:1.13.1")
    implementation("androidx.lifecycle:lifecycle-viewmodel-compose:2.11.1")
    implementation("androidx.core:core-ktx:1.20.0")
}
