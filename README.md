# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 8 Open-World Engine (`0.8.0-phase8`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v9）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 8 実装済みコア機能（`0.8.0-phase8`）
- **Zero-Reallocation 動的解像度スケーリング（DRS × SGSR 2.0 / TAAU、`Q84:A`）**：固定 `PhysicalAliasPool` 内で TBDR `renderArea`・`Viewport`・Hi-Z・GTAO・SSR・Ray Query・3×3 デノイザ・SGSR 2.0 Convert を `effectiveDrsScale`（`1.0 -> 0.65`）へ動的縮小し、非にじみ UV クランプ＆整数クランプ `texelFetch` によりスワップチェーン再構築ゼロでネイティブ解像度へアップスケール。
- **動的車両＆16 ボーン歩行者 CSM シャドウキャスター（`Q85:A`）**：新規 `shaders/shadow_csm_dynamic.vert` を Cascades 0–1（0〜45m、`Nominal`/`Light`/`Moderate` のみ有効）へ統合し、走行車両およびライブ GPU スキニング歩行者の太陽光シャドウを描画。
- **48B 指向性車両ヘッドライト／テールライト・スポットコーン（`Q86:A`）**：`CityLightGpu` を 48 バイト（`spotDirCosAngle`）へ拡張し、`deferred_lighting.frag`・`volumetric_fog.comp`・`rt_reflections_rq.comp` の全パスで前方ヘッドライト光束・後方テールライト照射と点光源互換を物理整合評価。
- **AAudio ホットプラグ自動復旧＆Android 17 安全インセット／`density` 継続性（`Q87:A`）**：`AAudioStreamBuilder_setErrorCallback`＋コールバック外での有界指数バックオフ再接続（上限 8 回）、`MainActivity.java` の `displayCutout | captionBar | systemGestures` 動的余白追従、および `AndroidManifest.xml` の `density|fontScale` 宣言を統合。
- **Phase 1〜7 基盤継承**：`2.25 km²` 全域 4-CSM 深度整合・5 幕キャンペーン、4-CSM 有影ゴッドレイ、GPU 閉ループ自動露出、3×3 Joint-Bilateral 反射デノイザ、`VK_QCOM_tile_memory_heap` プローブ、Save Vault v3（`ML-DSA-65`）、16KB ELF/`GNU_RELRO`、および 5 段階自動品質ゲート。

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