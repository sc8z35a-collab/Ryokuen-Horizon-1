# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 18 Final Release (`0.18.0-phase18`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲーム（全 5 章オリジナルストーリー・5 地区 `2.25 km²` 都市・歩行＆右ハンドル GT 車両運転・6 基 Civic Grid ノード調査＆第 5 章 3 分岐エンディング）。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v19）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## すぐ遊ぶ（Android 16〜17+ / POCO F7 以上でのインストール＆起動）
```bash
# 1. 全 5 品質ゲート検証＋署名済み 16KB 整列 APK をビルド（または GitHub Releases の v0.18.0 APK を取得）
./scripts/verify_all.sh

# 2. Android 端末（arm64-v8a / Android 16-17+ / Vulkan 1.3+）へインストールして起動
adb install -r build/direct-apk/RyokuenHorizon-release.apk
adb shell am start -n com.ryokuen.horizon/.MainActivity
```
- **操作方法**：左画面バーチャルスティック／WASD／ゲームパッド左スティックで移動・運転、右画面ドラッグ／マウス／右スティックで視点操作、下部 HUD の `DRIVE / EXIT`・`SCAN`・`WEATHER`・`SAVE`・Act 5 判定ボタンで全 5 章をプレイ可能。

## Phase 18 最終仕上げコア機能（`0.18.0-phase18`）
- **`ProfilingManager` 主スレッド直列化・明示解除 ＆ 24 時間鮮度・`SIGKILL` 診断＋60 秒回復リース（`Q137:A`）**：[`AnomalyProfilerBridge`](app/src/main/java/com/ryokuen/horizon/telemetry/AnomalyProfilerBridge.java) を `Context.getMainExecutor()` へ直列化し `MainActivity.onDestroy()` の `nativeDestroy()` 直前で `unregister()` を確実に実行。`ApplicationExitInfo` に 24 時間鮮度ウィンドウと `!ActivityManager.isLowMemoryKillReportSupported()` 端末向け `REASON_SIGNALED`＋`SIGKILL(9)` 判定を追加し、[`RenderGraphGovernor`](app/src/main/cpp/core/render_graph_governor.hpp) に 60 秒安定 Nominal＋メモリ使用率 `<72%` で安全モードを自動解除する回復リースを導入。
- **`VK_KHR_acceleration_structure` スクラッチ整列契約 ＆ RT メモリ全量計上（`Q139:A`）**：[`vk_raytracing_plan.hpp`](app/src/main/cpp/graphics/vk_raytracing_plan.hpp) / [`vk_raytracing.cpp`](app/src/main/cpp/graphics/vk_raytracing.cpp) で `minAccelerationStructureScratchOffsetAlignment` を動的取得し、静的 BLAS・Arena BLAS・TLAS スクラッチ・TLAS インスタンス全バッファで 64-bit オーバーフロー不能な事前パディング＆整列 BDA を保証。RT 割当全量を `rtBudgetTracker_` で計上・部分初期化ロールバック時も 0-byte 解放。
- **複数書込 RAW/WAR/WAW 厳密 RenderGraph ＆ ゼロノード Flat Sparse-Set ECS ＆ 境界防御（`Q138:A`, `Q140:A`, `Q141:A`）**：[`render_graph.cpp`](app/src/main/cpp/graphics/render_graph.cpp) で宣言順の複数書込 RAW/WAR/WAW 依存辺・未初期化 Transient 読取拒否・64-bit オーバーフロー拒否を実装。[`ecs.hpp`](app/src/main/cpp/core/ecs.hpp) をゼロノード Flat Sparse-Set＋`UINT32_MAX` 世代永久退避＋逆順走査安全 `each()`＋`O(1)` `aliveCount()` へ刷新。`AssetIntegrityManifest` 厳格 64 桁小文字 hex・重複パス拒否、`VehiclePhysics` `NaN/Inf` 防火壁、`StreamingCache` 予算超過フェイルクローズ退避を完備。
- **Phase 1〜17 基盤継承**：クラッシュ整合 `KeystoreSaveVault`（POSIX `ATOMIC_MOVE`＋親ディレクトリ `fsync`＋欠落窓ゼロ backup）、有界集約 `AsyncSaveDispatcher`、Wait-Free 3 スロット `TripleBuffer<SpatialAudioParams>`、`swapchainBudgetTracker_`、熱スキップ物理エイリアス読取遮断、全時間的シェーダ `NaN/Inf` 防火壁、2 フレーム Arena/BLAS 退避検疫、厳格 glTF 2.0/`RYKC` 検証、`HapticsRateLimiter`、`RYKPSO1` PSO 封筒、16KB ELF/`GNU_RELRO`。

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