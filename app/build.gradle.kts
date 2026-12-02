plugins {
    id("com.android.application")
}

android {
    namespace = "com.ryokuen.horizon"
    compileSdk = 36
    buildToolsVersion = "36.0.0"
    ndkVersion = "30.0.16248370"

    defaultConfig {
        applicationId = "com.ryokuen.horizon"
        // Targeting Android 16-17+ flagship baseline (POCO F7 / HyperOS 3+)
        minSdk = 35
        targetSdk = 36
        versionCode = 12
        versionName = "0.12.0-phase12"

        ndk {
            // 64-bit ARMv8 only (16 KB page size & modern Vulkan 1.3 baseline)
            abiFilters += "arm64-v8a"
        }

        externalNativeBuild {
            cmake {
                cppFlags += listOf("-std=c++20", "-O2")
                arguments += listOf(
                    "-DANDROID_STL=c++_static",
                    "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON"
                )
            }
        }
    }

    // Play Asset Delivery install-time pack with Texture Compression Format Targeting (#tcf_astc, Q62:A)
    assetPacks += listOf(":asset_packs:ryokuen_textures")

    bundle {
        texture {
            enableSplit = true
            defaultFormat = "etc2"
        }
    }

    buildTypes {
        debug {
            isDebuggable = true
            isMinifyEnabled = false
            externalNativeBuild {
                cmake {
                    cppFlags += listOf("-DRYOKUEN_ENABLE_VK_VALIDATION=1", "-DRYOKUEN_ENABLE_APA_MARKERS=1")
                }
            }
        }
        release {
            isDebuggable = false
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            ndk {
                debugSymbolLevel = "SYMBOL_TABLE"
            }
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.31.6"
        }
    }

    packaging {
        jniLibs {
            // Required for uncompressed 16 KB zip-aligned .so loading on Android 15/16/17+
            useLegacyPackaging = false
        }
        resources {
            excludes += setOf("/META-INF/{AL2.0,LGPL2.1}")
        }
    }

    lint {
        abortOnError = false
    }
}

dependencies {
    // Zero runtime third-party Java/AndroidX dependencies in Phase 1 to minimize supply-chain attack surface.
}
