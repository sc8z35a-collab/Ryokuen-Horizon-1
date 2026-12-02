# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 9 Open-World Engine (`0.9.0-phase9`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v10）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 9 実装済みコア機能（`0.9.0-phase9`）
- **Zero-Sync-Hazard Vulkan 1.3 完全ダブルバッファリング＆TAAU/SGSR 2.0 出力パリティ（`Q90:A`）**：全 CPU 更新 UBO/SSBO（`lightBuffers_`・`computeParamsUbos_`・`cullClusterBuffers_`）・全コンピュートディスクリプタセット（`frameSlot × pingPongB` 4 セット分離）・RT TLAS/UBO を `kFramesInFlight = 2` へ二重化し、`taau_fallback.comp` のデュアル出力化により `postDescSet_` 毎フレーム更新（`VUID-vkUpdateDescriptorSets-None-03047`）を撤廃・非 Adreno 機の Bloom/Auto-Exposure を完全統合。
- **永続 5-Mip RG32F Min/Max Hi-Z ピラミッド＆コンサバティブ GPU オクルージョンカリング（`Q91:A`）**：`hiZTex_` を非エイリアシング永続 5-Mip RG32F（`.r`=最近距離 max / `.g`=最遠遮蔽 min）へ移行し、`gpu_cull.comp` に前フレーム DRS サブレクト対応 8 頂点 AABB 遮蔽判定（初回／DRS 変化／`>6m` 移動／`>8.1°` 急旋回時は自動フェイルオープン）を統合。
- **シームレス 15% CSM 境界遷移・Reverse-Z コンタクトシャドウ・コンテキスト光学（`Q92:A`, `Q93:A`）**：`deferred_lighting.frag` のカスケード末尾 15% エルミート遷移ブレンド、`gtao_halfres.comp`（RG8 出力）への近距離 6-tap Reverse-Z スクリーン空間コンタクトシャドウ統合（`Nominal`/`Light` 熱ティア限定）、および 128B `PostPushGpu` 枠内でのスキャナー／高速運転 DoF・降雨時画面周縁レンズ水滴屈折（`Nominal` 限定）を実装。
- **Phase 1〜8 基盤継承**：Zero-Reallocation DRS (`1.0→0.65`)、Cascade 0–1 動的車両＆16 ボーン歩行者 CSM シャドウ、48B 指向性ヘッドライト／テールライト、NDK デッドロック回避 AAudio 自動復旧、Android 17 動的 `WindowInsets`・`density|fontScale` 継続性、Save Vault v3（`ML-DSA-65`）、16KB ELF/`GNU_RELRO`、および 5 段階自動品質ゲート。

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