# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 7 Open-World Engine (`0.7.0-phase7`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v8）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 7 実装済みコア機能（`0.7.0-phase7`）
- **2.25 km² 全域走破・外縁地区 4-CSM シャドウ整合・車両乗降同期（`Q77:A`）**：`graphics/csm_calculator.cpp` の深度符号バグを修正して 1500m×1500m 全域の 4-CSM シャドウ投影を維持。`world/world_streamer.hpp` の単一境界定数（`±735m`）を歩行・車両へ統一展開し、`worldRevision()` コライダキャッシュ・車両乗降ハンドオフ・現在セル追従型の群衆／交通 AI 再配置を統合。
- **4-CSM 有影ボリュメトリック光条＋厳密逆指数 Froxel 深度同期＋完全 GPU 閉ループ自動露出（`Q78:A`, `Q79:A`）**：`shaders/volumetric_fog.comp` にサーマル連動 4-CSM シャドウサンプリングと勾配ディザリングを追加。`shaders/post_agx_hdr.frag` の Froxel 参照を厳密逆指数式へ統一して二重フォグを解消し、新規 `shaders/auto_exposure_reduce.comp` により 256 ビン対数輝度ヒストグラムから CPU リードバックゼロで時間順応露出を直結。
- **3×3 Joint-Bilateral 反射デノイザ＋エネルギー保存フレネル合成（`Q80:A`）**：新規 `shaders/reflection_denoise.comp` で half-res 1-spp SSR/RT 反射を深度・法線・粗さ保存デノイズ（`PhysicalAliasPool` 再利用）し、`post_agx_hdr.frag` で `uGbuf1` 粗さ・Schlick フレネルに基づくエネルギー保存合成へ刷新。
- **レンダラ 3 ユニット構造分割＆`VK_QCOM_tile_memory_heap` プローブ＆Android 17 防御（`Q81:A`, `Q82:A`）**：2,021 行の `vulkan_renderer.cpp` を `vk_device_context.cpp`・`vk_pipeline_builder.cpp`・`vulkan_renderer.cpp` へ責務分割。`VK_QCOM_tile_memory_heap` 検出、Android 17 App Bubbles/PiP 極小サーフェス・連続 `OUT_OF_DATE` 抑止ガード、およびセーブデータ NaN/Inf・`±735m` 範囲外拒否を実装。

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