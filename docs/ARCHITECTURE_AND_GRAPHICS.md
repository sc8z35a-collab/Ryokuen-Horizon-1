# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 4）

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.4.0-phase4`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、実フレーム時間およびドライバー固有の RT 拡張構成は起動時動的プローブ＋実機 APA 計測で確定する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Vulkan Pre-Rotation**（`https://developer.android.com/games/optimize/vulkan-prerotation`、更新 2026-10-28）：Swapchain の `preTransform` を OS の `currentTransform` に一致させ、クリップ空間 MVP を回転させて SurfaceFlinger 回転パスを回避。
- **フレームレート設定＆ADPF GPU 計測通知**（`https://developer.android.com/media/optimize/performance/frame-rate`、更新 2026-11-19 / `https://developer.android.com/ndk/reference/group/a-performance-hint`、更新 2026-08-27）：`ANativeWindow_setFrameRate()` を FPS 変化時のみ呼び出し、`AWorkDuration` + `APerformanceHint_reportActualWorkDuration2()` で CPU/GPU 実測時間を通知。
- **Android Performance Analyzer（APA）**（`https://developer.android.com/android-performance-analyzer/run`、更新 2026-09-02）：Debug/Profile 限定で `VK_EXT_debug_utils` の `vkCmdBeginDebugUtilsLabelEXT` を各 Render Graph パスへ自動発行。
- **Play Asset Delivery `#tcf_astc`**（`https://developer.android.com/guide/playcore/asset-delivery/texture-compression`、更新 2026-11-13）：`asset_packs/ryokuen_textures` に `#tcf_astc` と ETC2 フォールバックを分離配置。
- **Android 17 対応**（`https://developer.android.com/about/versions/17/features?hl=ja`、更新 2026-11-04）：`ProfilingManager` `TRIGGER_TYPE_ANOMALY`、`Background audio hardening`、`Per-app keystore limits`、16KB ELF/RELRO 整合。

---

## 2. Phase 4 モジュラー Vulkan Render Graph & オープンワールド構成

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2 / SHA-256 Chunks + Octahedral HLOD)"] --> B["MissionDirector (Act 1-5 + Horizon-Log Scanner) + Physics + Crowd AI"]
    B --> C["Pre-Geometry Compute: 16-Bone Skinning + GPU Cull + Sky LUT"]
    C --> D["4-Cascade CSM + TBDR G-Buffer/Deferred (Pre-Rotated Clip + R16G16F Velocity)"]
    D --> E["Aliased Shared VkDeviceMemory Pool: Hi-Z + GTAO + Stochastic SSR + 35m Bubble BLAS/TLAS Ray Query"]
    E --> F["SGSR 2.0 (2-Pass) / TAAU Ping-Pong + 256-Bin Auto-Exposure + Dual-Kawase Bloom (Selective FP16)"]
    F --> G["Swapchain Post AgX HDR10 PQ + Diegetic Horizon-Log Visor Scanner"]
```

### 2.1 レンダラーのモジュラー分割と物理メモリエイリアシング（`Q55:A`）
- `graphics/vulkan_renderer.cpp`（デバイス・フレームオーケストレーション）、`graphics/vk_render_graph_passes.cpp`（イメージ・パイプライン・ディスクリプタ構築）、`graphics/vk_memory_pool.hpp/.cpp`（64KB アライン済み共有 `VkDeviceMemory` 物理エイリアスプール）、`graphics/vk_raytracing.hpp/.cpp`（静的都市 BLAS＋35m 動的バブル TLAS＋`rt_reflections_rq.comp` 実稼働）、`graphics/vk_debug_markers.hpp`（Debug/Profile 限定 APA ラベル）へ責務分離。
- 10 種の一時 Compute ターゲット（`HiZ`, `GTAO`, `SSR`, `RT`, `SGSR2 MDA/YCoCg`, `Upscaled`, `Bloom Mip0/Mip1/Up`）を `computePhysicalAliasPlan()` と `VulkanAliasedMemoryPool` で共有 `VkDeviceMemory` ヒープへ実バインドし、書き込み開始時は `VK_IMAGE_LAYOUT_UNDEFINED` からの明示バリアを発行する。

### 2.2 5 地区 2.25 km² ストリーミング＆Act 1〜5 ストーリー（`Q57:A` / `Q58:A` / `Q59:A`）
- `world/world_streamer.hpp/.cpp` が 5×5 グリッド（300m セル＝1,500m×1,500m）上で Neon Core／Harbor Port／Old Arcade／Hillside Residences／Industrial Plant の 5 地区を 3×3 アクティブ窓（1 セル/フレーム上限）＋遠景 16 セルの 8 方向オクタヘドラル HLOD で管理する。
- `gameplay/mission_director.hpp/.cpp` が Act 1〜5 の進行とダイエジェティック暗号スキャナ『Horizon-Log』を制御し、追加レンダーパスなしで `post_agx_hdr.frag` の深度・エッジ強調およびターゲット照準レティクルを描画する。

---

## 3. セキュリティベースライン監査（Phase 4 強化済）

| セキュリティ軸 | Phase 4 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性（23 資産）** | 21 `.spv`＋`.glb`＋`.ktx2` を起動時定数時間 SHA-256 検証（フェイルクローズ）。 | APK 再梱包・個別バイナリ差し替え防止。 |
| **チャンク境界防御（`Q59:A`）** | `WorldChunkHeader`（マジック・頂点/インデックス数上限・2 MiB 上限・NaN 検査・SHA-256 照合）。異常セルは安全スキップ。 | 不正メッシュ注入による OOM／クラッシュ／改ざん防止。 |
| **セーブ v2 抗ロールバック（`Q60:A`）** | `KeystoreSaveVault`（単一 StrongBox/TEE 鍵、AAD にスキーマ v2＋単調増加世代カウンタを拘束）＋`SaveSerializer` v1→v2 自動移行＋`.bak` 復旧。 | 暗号文巻き戻し攻撃（ロールバック）と破損データからの安全な回復を両立。 |
| **Debug 限定計装・16KB ELF** | `VK_LAYER_KHRONOS_validation` および `VK_EXT_debug_utils` は Debug/Profile 限定で Release から完全除去。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番オーバーヘッド・デバッグ情報露出・Android 17 Safer Native DCL 違反を防止。 |

---

## 4. 5 段階自動品質ゲート（`scripts/verify_all.sh`）
1. **Gate 1**：全 21 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB/KTX2＋PAD `#tcf_astc`/ETC2 生成＋統合 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（物理エイリアス非重複・35m RT バブル・Pre-Rotation・5 地区 1,000 回セル横断＆チャンク改ざん拒否・Act 1〜5 進行・Save v1→v2 移行＆抗ロールバック・PAD ディスク検証を網羅）。
3. **Gate 3**：全 13 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告必須）。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.4.0-phase4` Debug/Stripped Release APK・分離シンボル生成。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 終端整合・専用 `LOAD` 分離・`GNU_STACK RW` を検証。
