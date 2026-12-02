# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 10 Open-World Engine (`0.10.0-phase10`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v11）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 10 実装済みコア機能（`0.10.0-phase10`）
- **Temporal Reflection Accumulation ＋ 3×3 分散クリップ（`Q96:A`, `Q100:A`）**：半解像度 `RGBA16F` 永続履歴 `reflHistoryA_/B_` と 4 静的計算ディスクリプタセットにより、1-spp SSR/RT 濡れ路面反射のチラつきをレイ数増加なしで抑制（速度応答 EMA・3×3 重み付き標準偏差クランプ・DRS 変化／テレポート時フェイルオープンリセット）。
- **Temporal 3D Froxel Volumetric Fog 再投影（`Q97:A`, `Q100:A`）**：`160×90×32` 永続 3D 二重化 `froxelFogA_/B_` と静的 `postDescSets_[2]` を導入し、`prevFroxelViewProj` による逆指数 Z 変換再投影（Vulkan Pre-Rotation 0/90/180/270° 不変）で CSM ゴッドレイと移動車両ヘッドライト光束のスライス点滅を抑制。
- **3D 深度／高架下遮蔽視差降雨・車両タイヤ水しぶき・HLOD 地平線大気整合（`Q98:A`）**：`deferred_lighting.frag` の 2D 雨線を 3 層物理深度＋高架下シェルター遮蔽へ刷新し、濡れ路面走行車両テールライト後方へタイヤ水しぶきミストを重畳、`hlod_impostor.frag` の遠景を `sky_lut.comp` 地平線へ整合。
- **検証済み 3-Mip KTX2/ASTC 4×4 ＆ GLB 実 GPU アップロード結合（`Q99:A`, `Q100:A`）**：SHA-256＋`parseKtx2ImageStrict` 境界検証済み 3-mip `asphalt_wet_astc4x4.ktx2`（`textureCompressionASTC_LDR` 照合＋非対応 GPU 用 RGBA8 安全フォールバック）を `gbuffer_city.frag` (`binding=7`) で路面サンプリングし、`tinygltf v3 (TG3_STRICT)` 検証済み `ryokuen_beacon.glb` を CSM／G-Buffer で実描画。
- **Phase 1〜9 基盤継承**：Zero-Sync-Hazard `kFramesInFlight = 2` 完全二重化、永続 5-Mip RG32F Hi-Z 遮蔽カリング、15% CSM 境界ブレンド＋RG8 コンタクトシャドウ、Zero-Reallocation DRS (`1.0→0.65`)、NDK デッドロック回避 AAudio 復旧、Android 17 動的 `WindowInsets`・Save Vault v3（`ML-DSA-65`）、16KB ELF/`GNU_RELRO`、および 5 段階自動品質ゲート。

## ビルド＆全 5 品質ゲート検証
```bash
./scripts/verify_all.sh
```

## 実機 POCO F7（Android 16〜17+）自動計測＆APA Perfetto トレース
```bash
./scripts/device_bench_poco_f7.sh --apk build/direct-apk/RyokuenHorizon-debug.apk --perfetto --enforce-budget
```

## Android 17 APK Signature Scheme v3.2（古典＋`ML-DSA-65`）環境診断
```bash
./scripts/sign_apk_v32_pqc.sh --check-env
```