# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 13）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.13.0-phase13`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・起動完全性ログ（`RyokuenVkCtx`）・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **ITU-R BT.2100-3（2025-02 承認）／SMPTE ST.2084 PQ ＆ 量子化バンディング対策（`2026-12-02` 確認）**：10-bit ST.2084 PQ および 8-bit sRGB AMOLED 出力における暗部階調バンディング抑止として、出力ビット深度別（`±1/255`・`±1/1023`）の零平均 Triangular-PDF ディザリングを適用。
- **NIST FIPS 180-4 SHA-256（`2026-12-02` 確認）**：起動時アセット検証だけでなく Save Schema v4（124 B）の内側完全性検証にも定数時間 SHA-256 照合を適用し、C++ 境界単体でも暗号学的改ざん検知を担保。
- **Vulkan Features・Descriptor Set ＆ Sync Validation 仕様（`2026-12-02` 確認）**：`VkPhysicalDeviceFeatures::textureCompressionASTC_LDR`、`vkUpdateDescriptorSets(3)`（`VUID-vkUpdateDescriptorSets-None-03047`）、LunarG Synchronization Validation（`WRITE_AFTER_READ` ハザード）に準拠し、全 CPU 更新バッファ・TLAS・コンピュートディスクリプタセットを `kFramesInFlight = 2` へ完全分離、かつ `postDescSets_[2]` を静的化。
- **Android 17 GA（2026-06-16）＆ QPR 3 Beta 5（2026-12）**：App Bubbles / Bubble Bar / Desktop interactive PiP、`ML-DSA-65` PQC Keystore、Keystore 鍵上限、`Safer Native DCL—C`、任意アスペクト比リサイズ・`WindowInsets`、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`（固定空間ハッシュ化による毎フレームヒープ断片化排除）。
- **Android NDK AAudio 低遅延・切断復旧仕様（`2026-12-02` 確認）**：`AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`、`AAUDIO_SHARING_MODE_EXCLUSIVE`（失敗時は即 `SHARED` へフォールバック）、2×バースト・ダブルバッファ調整、`AAudioStreamBuilder_setErrorCallback()` 登録＋コールバック外スレッドでの `stop/close/reopen`。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**：Build-Tools 37+ 向け `scripts/sign_apk_v32_pqc.sh` により、ローカル Build-Tools 36.0.0 環境では `STANDBY`、Build-Tools 37+ 環境で自動有効化。

---

## 2. Phase 13 モジュラー Vulkan Render Graph・反応型 AI・永続化・セキュリティパイプライン

```mermaid
flowchart LR
    A["WorldStreamer + Zero-Alloc Fixed Spatial Grid + Reactive Traffic/Ped AI"] --> B["VulkanGeometryArena (9-Slot DMA + HLOD) + Collider-Safe Vehicle Spawn"]
    B --> C["Stage 1 (Double-Buffered): 16-Bone Skinning + Prev-HiZ Cull + Night/Cloud/Flash Sky LUT"]
    C --> D["Stage 2-3: Global 4-CSM + DRS TBDR G-Buffer (Underpass Dry Mask) + Lightning Surface Sheen"]
    D --> E["Stage 4: Persistent 5-Mip RG32F Hi-Z + RG8 GTAO/ContactShadow + Flash-Synced 3D Froxel Fog A/B"]
    E --> F["Stage 5-6: Dynamic-Step Hi-Z SSR [4..32] / GGX+SkyVis RT -> Temporal Denoise A/B -> SGSR 2.0 / TAAU"]
    F --> G["Stage 7-8: Unified Auto-Exposure + Bloom -> Static postDescSets_[2] -> AgX + TPDF OLED Dither"]
```

### 2.1 空・路面・フォグ物理一貫化＆ゼロ UBO 拡張稲妻イラディアンス結合（`Q112:A`）
- [`shaders/deferred_lighting.frag`](../shaders/deferred_lighting.frag) から Phase 12 空 LUT を遮蔽していた旧正弦波雲を撤去し、既存パディング [`FrameUniformBufferGpu::lightningFlashBits`](../app/src/main/cpp/graphics/vulkan_renderer.hpp)（`304 B` 無拡張、`std::bit_cast<uint32_t>`）から稲妻閃光強度を復元して路面・ファサードの天頂拡散＋濡れ鏡面ハイライトへ結合（高架下シェルター遮蔽＆FP16 安全上限 `<= 12.0` クランプ付き）。
- [`shaders/gbuffer_city.frag`](../shaders/gbuffer_city.frag) の `shadingModel == 3`（濡れたアスファルト）へ高速道路高架下（`abs(z + 55.0)`、`8.2m..10.2m` 平滑減衰）のドライ路面マスクを追加し、水たまり・波紋・路面暗化を雨パーティクルおよび音響ゾーンと物理一致化。
- [`shaders/volumetric_fog.comp`](../shaders/volumetric_fog.comp) が既存未使用 [`FroxelUniformsGpu::shadowFlags[2]`](../app/src/main/cpp/graphics/vk_internal_structs.hpp)（`224 B` 無拡張）から稲妻閃光を復元し、高架下遮蔽付きの青白フォグ散乱を加算（閃光時は Froxel 即時ディスパッチ＋時間混合 `temporalAlpha` ブーストで遅延スマッジを防止）。

### 2.2 ゼロアロケーション固定空間グリッド＆反応型交通・歩行者回避 AI（`Q113:A`）
- [`CrowdTrafficSimulation`](../app/src/main/cpp/world/crowd_traffic_ai.cpp) から毎フレーム `std::unordered_map` 動的再構築および地区移動時の `std::vector` 再確保を排除し、256 バケット固定配列＋侵入型次インデックス配列（9 セル重複バケット防止付き）へ置換。
- NPC 車両が同車線前方の徒歩プレイヤー／プレイヤー車両を速度連動制動距離で検知し、`emergencyBraking` による急制動＋2.6 秒クールダウン付きクラクションイベントを発火（[`SpatialAudioEngine`](../app/src/main/cpp/audio/spatial_audio_engine.cpp) で `410 Hz + 515 Hz` デュアルトーン合成・ステレオ ILD パン）。歩行者は高速接近車両（`> 2.5 m/s`）の前方危険楕円内で 30Hz へ即昇格し歩道側へ緊急退避する。

### 2.3 Save Schema v4（FIPS 180-4 `Sha256`＋コライダ安全車両ポーズ復元）（`Q114:A`）
- [`SaveSerializer`](../app/src/main/cpp/core/save_format.hpp) を 124 B Schema v4 へ昇格し、内側完全性検証を `fnv1a64` から既存の FIPS 180-4 [`Sha256`](../app/src/main/cpp/core/asset_integrity.hpp)（32 B 定数時間照合）へ変更、`vehicleX/Y/Z/Yaw` および `inVehicle` を境界・有限値検証付きで永続化（v1/v2/v3→v4 自動移行対応）。
- [`VehiclePhysics::resolveSafeSpawnPosition`](../app/src/main/cpp/world/vehicle_physics.cpp) がロード時・遠隔召喚時に建物 AABB コライダ（クリアランス `1.65 m`）との干渉を検査し、干渉時はリング探索・地区大通り車線へ安全配置する。

### 2.4 Phase 10〜12 基盤継承
- 動的 SSR ステップ `[4..32]`、ビット深度別 Triangular-PDF OLED ディザ、夜間月盤/星野/3 オクターブ荒天雲＆決定的遅延雷鳴（`d / 343 m/s`）、車両衝突ハプティクス・濡れ足音・ミッション三角測量、階層 5-Mip Hi-Z SSR、GGX Ray-Query＋空可視性バウンス、NPC 4 台ドップラー＆AAudio `EXCLUSIVE`→`SHARED`、Temporal 反射/Froxel/視差降雨・実 GPU ASTC 4×4 / GLB ビーコンをすべて維持。

---

## 3. セキュリティベースライン監査（Phase 13 強化済）

| セキュリティ軸 | Phase 13 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **単調 `"RGEN"` v1 `.gen` 昇格ロック＆耐量子保護（`Q110:A`, `Q115:A`）** | [`KeystoreSaveVault.java`](../app/src/main/java/com/ryokuen/horizon/security/KeystoreSaveVault.java) がレガシー 8B `.gen` 初回読込時に `.gen`（`"RYOKUEN_GEN_V1:"`）と `.gen.bak`（`"RYOKUEN_GEN_BAK_V1:"`）の 2 ファイルを 44B AES-256-GCM へ即時昇格（新規 Keystore 鍵 0 個）。昇格後の 8B ダウングレード・`.gen` 単体削除・AAD 流用・`primary < bak` 巻き戻しをすべてフェイルクローズ拒否（クラッシュ時の `primary > bak` のみ自己修復）。 | 移行後の平文 8B `.gen` 差し戻し、単体 `.gen` 消去、ドメイン越境 AAD リプレイを遮断。 |
| **Save Schema v4 内側 FIPS 180-4 SHA-256＆境界防御（`Q114:A`）** | 外側 AES-256-GCM＋Android 17 `ML-DSA-65` に加え、内側 `SaveSerializer` が 32 B 定数時間 SHA-256 検証＋車両座標・`inVehicle` 厳格検証＋コライダ安全配置を実施。 | 復号後の内側データ破損・改ざん・異常座標注入による壁めり込み／未定義動作を防止。 |
| **統合アセット完全性＆実機可観測性（29 資産）** | 27 `.spv`＋`.glb` (`TG3_STRICT`)＋3-mip `.ktx2` (`parseKtx2ImageStrict`) を起動時定数時間 SHA-256 検証（フェイルクローズ）。`device_bench_poco_f7.sh` が `RyokuenVkCtx` 検証失敗を自動検知。 | APK 再梱包・不正 KTX2 によるヒープ OOB・実機起動失敗見逃しを防止。 |
| **ゼロアロケーション AI ＆ リアルタイム音響境界防御（`Q113:A`）** | 空間グリッドを固定配列化し毎フレームヒープ確保 0 回。`SpatialAudioParams` トリビアルコピー POD 維持・全インパルス（雷鳴・衝突・足音・クラクション）`isfinite` サニタイズ＋`[-1, 1]` ソフトリミッタ。 | Android 17 `MemoryLimiter` 負荷・オーディオ優先度逆転・NaN/Inf 爆音出力を構造防止。 |
| **Vulkan 同期・16KB ELF** | 全 CPU 更新バッファ／TLAS の `kFramesInFlight=2` 二重化＋静的 `postDescSets_[2]`＋16KB `PT_LOAD`/`GNU_RELRO` 整合＋`llvm-strip` 分離シンボル。 | `VUID-vkUpdateDescriptorSets-None-03047`・`WRITE_AFTER_READ` ハザード・本番シンボル露出を排除。 |

---

## 4. 5 段階自動品質ゲート＋JVM 暗号昇格ロック検証＋APA 実機検証ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 13 新規 4 スイート：高架下ドライ路面＆ゼロ UBO 稲妻イラディアンス境界、ゼロアロケーション空間グリッド＆NPC 緊急制動/クラクション＆歩行者高速車両回避、デュアルトーン警告クラクション音響 DSP＆NaN/Inf 防御、Save Schema v4 FIPS 180-4 SHA-256 1-bit 改ざん・v1/v2/v3 移行・コライダ安全車両復元を含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.13.0-phase13` Debug/Stripped Release APK・分離シンボル生成＋**実 JVM AES-256-GCM `"RGEN"` v1 コーデック＆実ファイルシステム単調昇格ロック（レガシー 8B 即時移行→8B ダウングレード拒否・`.gen` 削除拒否・AAD ドメイン越境拒否・スプリット書込修復・巻き戻し拒否）検証**＋明示 `Validation+APA` ビルド検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。
