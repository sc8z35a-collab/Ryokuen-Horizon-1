# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 12）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.12.0-phase12`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・起動完全性ログ（`RyokuenVkCtx`）・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **ITU-R BT.2100-3（2025-02 承認）／SMPTE ST.2084 PQ ＆ 量子化バンディング対策（`2026-12-02` 確認）**：10-bit ST.2084 PQ および 8-bit sRGB AMOLED 出力における暗部階調バンディング抑止として、出力ビット深度別（`±1/255`・`±1/1023`）の零平均 Triangular-PDF ディザリングを適用。
- **Vulkan Features・Descriptor Set ＆ Sync Validation 仕様（`2026-12-02` 確認）**：`VkPhysicalDeviceFeatures::textureCompressionASTC_LDR`、`vkUpdateDescriptorSets(3)`（`VUID-vkUpdateDescriptorSets-None-03047`）、LunarG Synchronization Validation（`WRITE_AFTER_READ` ハザード）に準拠し、全 CPU 更新バッファ・TLAS・コンピュートディスクリプタセットを `kFramesInFlight = 2` へ完全分離、かつ `postDescSets_[2]` を静的化。
- **GPU Pro 5 Hi-Z SSR ＆ SIGGRAPH 2015 Real-Time Rendering（`2026-12-02` 確認）**：Uludag 階層 Hi-Z スクリーンスペース反射（Reverse-Z 最近接 `.r` セルスキップ探索）にサーマル／フレーム予算連動の動的ステップ上限（`[4..32]`）を結合し、Frostbite 時間的再投影ボリューメトリック／分散クリッピング反射デノイズを Zero-Reallocation DRS 境界へ適応。
- **Android 17 GA（2026-06-16）＆ QPR 3 Beta 5（2026-12）**：App Bubbles / Bubble Bar / Desktop interactive PiP、`ML-DSA-65` PQC Keystore、`Safer Native DCL—C`、任意アスペクト比リサイズ・`WindowInsets`（`displayCutout | captionBar | systemGestures`）、`density|fontScale` 設定変更継続性、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **Android NDK AAudio 低遅延・切断復旧仕様（`2026-12-02` 確認）**：`AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`、`AAUDIO_SHARING_MODE_EXCLUSIVE`（失敗時は即 `SHARED` へフォールバック）、2×バースト・ダブルバッファ調整、`AAudioStreamBuilder_setErrorCallback()` 登録＋コールバック外スレッドでの `stop/close/reopen`。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**：Build-Tools 37+ 向け `scripts/sign_apk_v32_pqc.sh` により、ローカル Build-Tools 36.0.0 環境では `STANDBY`、Build-Tools 37+ 環境で自動有効化。

---

## 2. Phase 12 モジュラー Vulkan Render Graph・環境物理・音響・セキュリティパイプライン

```mermaid
flowchart LR
    A["WorldStreamer + Live GPU GLB/KTX2 + StormLightningScheduler (d/343 m/s)"] --> B["VulkanGeometryArena (9-Slot DMA + HLOD) + Vehicle/NPC Collision & Footsteps"]
    B --> C["Stage 1 (Double-Buffered): 16-Bone Skinning + Prev-HiZ Cull + Night/Cloud/Flash Sky LUT"]
    C --> D["Stage 2-3: Global 4-CSM + GLB Beacon + DRS TBDR G-Buffer (ASTC 4x4) + Parallax Rain"]
    D --> E["Stage 4: Persistent 5-Mip RG32F Hi-Z + RG8 GTAO/ContactShadow + Temporal 3D Froxel Fog A/B"]
    E --> F["Stage 5-6: Dynamic-Step Hi-Z SSR [4..32] / GGX+SkyVis RT -> Temporal Denoise A/B -> SGSR 2.0 / TAAU"]
    F --> G["Stage 7-8: Unified Auto-Exposure + Bloom -> Static postDescSets_[2] -> AgX + Bit-Depth Triangular-PDF OLED Dither"]
```

### 2.1 動的 SSR ステップ予算・OLED Triangular-PDF ディザリング・実機ログ可観測性（`Q107:A`）
- [`RenderGraphSchedule::ssrMaxSteps`](../app/src/main/cpp/core/render_graph_governor.hpp)（`28 / 16 / 12`）を [`SsrUniformsGpu::stepParams[0]`](../app/src/main/cpp/graphics/vk_internal_structs.hpp)（`224 B <= 512 B`）経由で [`shaders/ssr_stochastic.comp`](../shaders/ssr_stochastic.comp) へ動的供給し、`[4..32]` へ厳格クランプしてサーマル負荷削減と TDR 上限保証を両立。
- [`shaders/post_agx_hdr.frag`](../shaders/post_agx_hdr.frag) 出力直前に既存 `hdrOutputMode` 位相を利用した零平均 Triangular-PDF IGN ディザリング（8-bit sRGB `±1/255`、10-bit ST.2084 PQ `±1/1023`）を追加し、AMOLED 暗部バンディングを抑制（プッシュ定数 `128 B` 無変更）。
- [`scripts/device_bench_poco_f7.sh`](../scripts/device_bench_poco_f7.sh) の `adb logcat` フィルタへ `RyokuenVkCtx`・`RyokuenBridge` を追加し、起動時 SHA-256 検証失敗を `assetIntegrityErrors` としてレポート＆ゲート失敗化。

### 2.2 夜間月盤・星野・荒天雲散乱＆決定的雷閃光・遅延雷鳴（`d / 343 m/s`）（`Q108:A`）
- [`shaders/sky_lut.comp`](../shaders/sky_lut.comp) に月盤・月暈・天頂星野・3 オクターブ荒天雲ドーム（光学的厚さ＋Mie シルバーライニング）および既存未使用 `weatherParams.w` 経由の稲妻閃光（UBO サイズ無変更）を追加。
- [`StormLightningScheduler`](../app/src/main/cpp/graphics/scene_lighting_culler.hpp) は `rainWetness >= 0.72` かつ非 `Severe` 熱ティアでのみ発火し、閃光フレームは奇数フレームでも Sky LUT を即時更新（`Severe` 時は閃光を即時 0 化し追加計算を抑止）。距離 `d ∈ [350..1400] m` に対し 20°C 音速 `343 m/s` 遅延でステレオ ILD パン付き雷鳴インパルスを [`SpatialAudioEngine`](../app/src/main/cpp/audio/spatial_audio_engine.cpp) へロックフリー送信する。

### 2.3 車両静的 AABB＋NPC 交通衝突テレメトリ・濡れ路面足音・ミッション三角測量（`Q109:A`）
- [`VehiclePhysics::step`](../app/src/main/cpp/world/vehicle_physics.cpp) が静的 AABB 壁衝突および NPC 交通車両（`DynamicVehicleObstacle`）との XZ 分離・相対衝突速度（`lastImpactSpeedMs`）を算出し、`nativeRenderFrame` 戻り値ビット `8..11` の 4-bit 量子化強度経由で [`MainActivity.java`](../app/src/main/java/com/ryokuen/horizon/MainActivity.java) の Android 16 連続強度ハプティクスと衝突音へ連動。
- [`FirstPersonController::update`](../app/src/main/cpp/world/first_person_controller.cpp) が `walkBobPhase_` 半周期交差で左右交互の濡れ路面足音スプラッシュを発火し、[`MissionDirector::update`](../app/src/main/cpp/gameplay/mission_director.cpp) が距離指数減衰×水平方位整合の連続三角測量信号（`triangulationSignal01` / `SIG=XX%`）を出力する。

### 2.4 Phase 10〜11 基盤継承
- 階層 5-Mip Hi-Z SSR＋4 タップ粗さコーン、TLAS `instanceCustomIndex` 材質別 GGX Ray-Query＋熱制御 1-Ray 空可視性バウンス、最近接 4 台 NPC ドップラー＋湿潤タイヤハイドロプレーニング＋AAudio `EXCLUSIVE`→`SHARED` フォールバック、Temporal 反射・Temporal Froxel・視差降雨・実 GPU ASTC 4×4 / GLB ビーコンをすべて維持する。

---

## 3. セキュリティベースライン監査（Phase 12 強化済）

| セキュリティ軸 | Phase 12 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **AES-256-GCM 認証 `.gen` カウンタ＆耐量子保護（`Q110:A`）** | [`KeystoreSaveVault.java`](../app/src/main/java/com/ryokuen/horizon/security/KeystoreSaveVault.java) が `.gen` 単調増加カウンタを既存 Keystore AES-256-GCM 鍵＋スロット固有 AAD（`"RYOKUEN_GEN_V1:" + slot`）の 44B `"RGEN"` v1 形式で認証暗号化（旧 8B `.gen` からの自動移行付き、改ざん・スロット流用時はフェイルクローズ）＋Save Vault v3（Android 17 `ML-DSA-65`）＋`SaveSerializer` `±735m` 境界検証。 | `.gen` 直接改ざんや他スロット流用によるロールバック検知回避・改ざんセーブ読込を防御（単一鍵制限も遵守）。 |
| **統合アセット完全性＆実機可観測性（29 資産）** | 27 `.spv`＋`.glb` (`TG3_STRICT`)＋3-mip `.ktx2` (`parseKtx2ImageStrict`) を起動時定数時間 SHA-256 検証（フェイルクローズ）。`device_bench_poco_f7.sh` が `RyokuenVkCtx` 検証失敗を自動検知。 | APK 再梱包・不正 KTX2 によるヒープ OOB・実機での起動失敗見逃しを防止。 |
| **GPU TDR ＆ リアルタイム音響境界防御（`Q105:A`, `Q110:A`）** | 動的 Hi-Z SSR ステップを `[4..32]` 厳格クランプ＋軸ゼロ除算ガード＋DRS UV クランプ。`SpatialAudioParams` トリビアルコピー POD・単調イベント ID 1 回発火・全インパルス（雷鳴・衝突・足音）`isfinite` サニタイズ＋`[-1, 1]` ソフトリミッタ。 | GPU TDR ハング・オーディオ優先度逆転・NaN/Inf インパルスによる爆音・二重発火を構造防止。 |
| **Vulkan 同期・メモリ安全性（`Q90:A`, `Q100:A`）** | 全 CPU 更新 UBO/SSBO/TLAS の `kFramesInFlight=2` 二重化＋静的 `postDescSets_[2]`＋永続履歴の非エイリアシング化。 | `VUID-vkUpdateDescriptorSets-None-03047`・`WRITE_AFTER_READ` ハザードを構造排除。 |
| **Debug 限定計装・16KB ELF** | Validation / `VK_EXT_debug_utils` は Release 除外。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋JVM 暗号検証＋APA 実機検証ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 12 新規 4 スイート：動的 SSR ステップ `[4..32]`＆ビット深度別 Triangular-PDF OLED ディザリング、決定的雷閃光＆`d/343 m/s` 遅延雷鳴・`Severe` 抑止、車両 AABB/NPC 衝突＆濡れ路面足音＆ミッション三角測量、新規音響インパルス合成＆NaN/Inf 境界防御を含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.12.0-phase12` Debug/Stripped Release APK・分離シンボル生成＋**実 JVM AES-256-GCM `"RGEN"` v1 `.gen` ラウンドトリップ／1-bit 改ざん／クロススロット AAD リプレイ／旧 8B 移行検証**＋明示 `Validation+APA` ビルド検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。
