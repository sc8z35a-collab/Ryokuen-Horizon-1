# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 15）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.15.0-phase15`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・起動完全性ログ（`RyokuenVkCtx`）・フレーム時間・APA トレース・熱・`REASON_MEMORY_LIMITER` / `REASON_LOW_MEMORY` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Khronos Vulkan Guide — Swapchain Semaphore Reuse ＆ `VkPipelineCacheHeaderVersionOne`（`2026-12-02` 確認）**：`vkQueuePresentKHR` 待機セマフォはスワップチェーン画像数分確保し `imageIndex` 添字で参照すること（`docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html`）。PSO キャッシュは先頭 32 バイト（`headerSize` / `headerVersion` / `vendorID` / `deviceID` / `pipelineCacheUUID`）を物理デバイスと照合可能。
- **Android Developers — Optimize bitmap memory（2026-11-25 更新）＆ Monitor memory usage（2026-11-20 更新、`2026-12-02` 確認）**：Android 14（API 34）以降は `TRIM_MEMORY_RUNNING_*` / `MODERATE` / `COMPLETE` が送出されず（API 35 非推奨）、`TRIM_MEMORY_UI_HIDDEN (20)` と `TRIM_MEMORY_BACKGROUND (40)` の 2 段階解放および `ApplicationExitInfo`（`REASON_LOW_MEMORY` / `REASON_MEMORY_LIMITER`）監視に依拠する。
- **Android Game Development — Handle controller actions（2026-11-23 更新）＆ Desktop Windowing（2026-11-13 更新、`2026-12-02` 確認）**：ショルダートリガー両方式、D-Pad Hat、デスクトップ外部キーボード、フォーカス喪失時リセット。
- **NIST FIPS 180-4 SHA-256 ＆ ITU-R BT.2100-3（`2026-12-02` 確認）**：アセット検証・Save Schema v4・`RYKPSO1` PSO キャッシュ封筒の定数時間 SHA-256 検証、および 10-bit PQ / 8-bit sRGB Triangular-PDF OLED ディザリング。

---

## 2. Phase 15 同期堅牢化・自己検証型 PSO キャッシュ・耐障害回復パイプライン

```mermaid
flowchart LR
    A["DesktopGamepadInputMapper -> JNI C++ Trust-Boundary Sanitizer"] --> B["WorldStreamer + Zero-Alloc AI + Top-32 Light Culler"]
    B --> C["RYKPSO1 Self-Verifying PSO Cache (UUID + Manifest SHA-256)"]
    C --> D["Stage 1-5: Skinning + Hi-Z Cull + 4-CSM + DynSSR/RT (2x Arena BLAS Scratch)"]
    D --> E["Stage 6-8: Zero-Poison SGSR2/TAAU Reset Guard -> Per-Image Present Semaphores"]
    E --> F["onTrimMemory(20/40) + DeviceLostRecovery (3x Exp Backoff) + AsyncSaveDispatcher"]
```

### 2.1 Vulkan スワップチェーン同期完全準拠・ゼロ汚染時間履歴リセット＆RT スクラッチ二重化（`Q122:A`）
- [`vk_device_context.cpp`](../app/src/main/cpp/graphics/vk_device_context.cpp) および [`vulkan_renderer.cpp`](../app/src/main/cpp/graphics/vulkan_renderer.cpp) で `renderFinishedSems_` を `std::vector<VkSemaphore>` としてスワップチェーン画像数分確保し、取得した `imageIndex` で `vkQueueSubmit` / `vkQueuePresentKHR` を同期（トリプルバッファ FIFO 上の `VUID-vkQueuePresentKHR-pWaitSemaphores-03268` リスクを解消）。
- [`shouldResetTemporalUpscaleHistory`](../app/src/main/cpp/graphics/scene_lighting_culler.cpp) でリサイズ／SGSR2↔TAAU 切替／8m 超テレポート／急旋回／非有限姿勢を統合判定し、[`shaders/sgsr2_upscale.comp`](../shaders/sgsr2_upscale.comp) が `params.reset != 0u` 時に未初期化 `PrevHistoryOutput` の参照および `mix()` を完全短絡（IEEE-754 `NaN * 0.0` 永続汚染を根絶）。[`vk_raytracing.cpp`](../app/src/main/cpp/graphics/vk_raytracing.cpp) の Arena BLAS スクラッチを `kFramesInFlight` 二重化。

### 2.2 マニフェスト連動・自己検証型 `RYKPSO1` PSO キャッシュ封筒（`Q123:A`）
- [`pso_cache_envelope.hpp`](../app/src/main/cpp/core/pso_cache_envelope.hpp) が既存のストリーミング [`Sha256::Hasher`](../app/src/main/cpp/core/asset_integrity.hpp) を用い、48B ヘッダ（`RYKPSO1\0`＋サイズ＋`SHA-256(manifestDigest || vendorID || deviceID || pipelineCacheUUID || payload)`）と 32B `VkPipelineCacheHeaderVersionOne` を起動時に定数時間検証。HyperOS OTA ドライバ更新・シェーダ更新・断片破損を `vkCreatePipelineCache` 呼出前にフェイルクローズ破棄する。`VkApplicationInfo` も `0.15.0` へ同期。

### 2.3 Android 17 二段階 `onTrimMemory(20/40)`・指数バックオフ復帰・JNI 境界防御＆正式 CMake オプション（`Q124:A`, `Q125:A`）
- [`evaluateAndroidTrimMemory`](../app/src/main/cpp/core/memory_budget.hpp) が `TRIM_MEMORY_UI_HIDDEN (20)`（ストリーミング解放＋PSO 先行保存・品質維持）と `TRIM_MEMORY_BACKGROUND (40+)`（積極解放＋スクラッチ収縮＋`RenderGraphGovernor` 省メモリ降格）を分離。
- [`DeviceLostRecoveryController`](../app/src/main/cpp/core/device_lost_recovery.hpp) が `VK_ERROR_DEVICE_LOST` 時の再初期化を最大 3 回・指数バックオフ（`0.5s → 1.5s → 4.0s`）へ制限し、超過時は永久セーフ停止してテレメトリ `DevLostRec=n/3`（`!HALT`）を出力。
- [`sanitizePlayerInput`](../app/src/main/cpp/world/first_person_controller.hpp) が JNI `nativeSetInput` 入口で全 `jfloat` を有限値チェック・範囲クランプし、[`CMakeLists.txt`](../app/src/main/cpp/CMakeLists.txt) に正式 `option(RYOKUEN_ENABLE_VK_VALIDATION ...)` / `option(RYOKUEN_ENABLE_APA_MARKERS ...)` を定義。

---

## 3. セキュリティ・耐障害性ベースライン監査（Phase 15 強化済）

| 監査軸 | Phase 15 実装 | 脅威・障害対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **自己検証型 PSO キャッシュ封筒（`Q123:A`）** | [`PsoCacheEnvelope`](../app/src/main/cpp/core/pso_cache_envelope.hpp) の 32B Vulkan ヘッダ/UUID 照合＋マニフェスト連動 FIPS 180-4 SHA-256 検証＋破損時自動削除。 | OTA GPU ドライバ更新後の互換破綻・中途書込破損・`cacheDir` 改ざんによるドライバクラッシュを防止。 |
| **Vulkan 同期・時間履歴・GPU 異常耐性（`Q122:A`, `Q124:A`）** | Per-Swapchain-Image `renderFinishedSems_[imageIndex]`＋SGSR2 リセット短絡＋2x BLAS スクラッチ＋`DeviceLostRecoveryController`（3 回指数バックオフ）＋`onTrimMemory(20/40)`。 | プレゼン同期違反、リサイズ直後の `NaN` 画面汚染、GPU 異常時の 60Hz 再初期化スピン、Android 17 背景強制終了を防止。 |
| **多層入力境界防御＆非同期セーブ整合（`Q118:A`, `Q119:A`, `Q125:A`）** | Java `DesktopGamepadInputMapper`＋C++ JNI `sanitizePlayerInput` の二重有限値検証＋単一 FIFO `AsyncSaveDispatcher`＋`KeystoreSaveVault` 単調 `"RGEN"` ロック＋Save v4 SHA-256。 | NaN 軸注入、フォーカス喪失時の暴走、UI スレッド `fsync` ANR、ロールバック／ダウングレード改ざんを防止。 |
| **統合アセット完全性＆16KB ELF＆ビルド再現性** | 29 資産定数時間 SHA-256＋正式 CMake Validation/APA オプション＋16KB `PT_LOAD`/`GNU_RELRO`＋`llvm-strip` 分離シンボル。 | APK 再梱包、ビルドフラグ無視ドリフト、16KB 端末起動不能、本番シンボル露出を防止。 |

---

## 4. 5 段階自動品質ゲート＋実 Host JVM 総合検証＋APA 実機ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証（ゼロ汚染パッチ済み `sgsr2_upscale.comp` 含む）＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 15 新規 3 スイート：`RYKPSO1` 封筒改ざん/UUID不一致/マニフェスト更新拒否、時間履歴リセットガード＆`DeviceLostRecoveryController` 指数バックオフ、Android 17 `onTrimMemory(20/40)`＆JNI 入力サニタイズを含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.15.0-phase15` Debug/Stripped Release APK・分離シンボル生成＋実 Host JVM 総合検証＋正式 CMake オプション `-DRYOKUEN_ENABLE_VK_VALIDATION=ON -DRYOKUEN_ENABLE_APA_MARKERS=ON` ビルド＆リンクシンボル検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。
