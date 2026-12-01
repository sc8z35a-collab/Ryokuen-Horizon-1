plugins {
    id("com.android.asset-pack")
}

// Play Asset Delivery install-time pack with Texture Compression Format Targeting (Q62:A)
// Source layout:
//   src/main/assets/textures#tcf_astc/  -> delivered to ASTC GPUs (Adreno 825 / POCO F7)
//   src/main/assets/textures/           -> ETC2 fallback for legacy/non-ASTC GPUs
assetPack {
    packName.set("ryokuen_textures")
    dynamicDelivery {
        deliveryType.set("install-time")
    }
}
