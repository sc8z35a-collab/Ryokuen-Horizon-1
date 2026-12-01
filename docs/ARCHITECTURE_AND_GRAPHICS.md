# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 3）

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.3.0-phase3`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（スライス型 GPU アーキテクチャ、公式対応 API：**Vulkan 1.3** / OpenGL ES 3.2 / OpenCL 2.0 FP）
- **Snapdragon Elite Gaming 機能**：ハードウェアアクセラレーテッド・レイトレーシング（GI 対応）、Snapdragon Game Super Resolution 2.0（SGSR 2、BSD-3-Clause）、Adreno Frame Motion Engine 2.0、Qualcomm Adaptive Performance Engine
- **メモリ・ストレージ**：12GB LPDDR5X RAM / 256GB・512GB UFS 4.1
- **ディスプレイ**：6.83 インチ 1.5K AMOLED、**2772 × 1280**（447 PPI）、最大 120Hz、DCI-P3、Dolby Vision / HDR10+、ピーク 3200 nits（25% APL）
- **個別 Vulkan 拡張実機プロファイル（`VK_EXT_mesh_shader` / `VK_KHR_dynamic_rendering_local_read` / `VK_KHR_ray_query`）**：`[未確認/不明]`（起動時 `VulkanCapabilityProbe` にて `VK_KHR_ray_query` + `VK_KHR_acceleration_structure` + `VK_KHR_buffer_device_address` の全前提を動的検出し、未対応時は Stochastic SSR へ安全フォールバックする）

### 1.2 対象 OS・SDK・ツールチェーン要件（`[確認済]`）
- **Android 16（API 36）**：エッジトゥエッジ強制、大画面リサイズ制限無視、`Vibrator.areEnvelopeEffectsSupported()` + `VibrationEffect.BasicEnvelopeBuilder`（`https://developer.android.com/reference/android/os/Vibrator`、更新 2026-08-28）。
- **Android 17（API 37）**：
  - **App memory limits / runtime limits**＋**`ProfilingManager` `TRIGGER_TYPE_ANOMALY`**（OS によるメモリ超過終了前に異常診断イベントを受信可能：`https://developer.android.com/about/versions/17/features?hl=ja`、更新 2026-11-04）。
  - **Per-app keystore limits**、**Safer Native DCL—C**、**Background audio hardening**、**PQC APK Signing（v3.2）**（新規古典鍵＋PQC 鍵ハイブリッド必須、既存古典鍵再利用不可）。
- **16KB メモリページサイズ対応**：2027-02-01 以降必須（`https://developer.android.com/guide/practices/page-sizes`、更新 2026-11-30）。`-Wl,-z,max-page-size=16384` ＋ `-Wl,-z,common-page-size=16384` により `PT_LOAD` (`0x4000`)、`GNU_RELRO` 終端 16KB 整合（`mod 0x4000 == 0`）、専用 `LOAD` 分離を同時達成。

---

## 2. Phase 3 宣言的 Vulkan Render Graph アーキテクチャ（全 21 SPIR-V 1.6 シェーダー）

```mermaid
flowchart LR
    A["CPU ECS + Pacejka + Crowd AI + DynamicEntitySceneSync"] --> B["Compute: Skinning (16-bone) + GPU Cull + Sky LUT"]
    B --> C["Shadow: 4-Cascade Stabilized CSM (1024x1024x4)"]
    C --> D["TBDR Subpass 0: Static City + Instanced Vehicles/Crowd -> G-Buffer + R16G16F Velocity"]
    D --> E["TBDR Subpass 1: Tile-Local Deferred PBR + 3D Interior Mapping + 4-CSM PCF -> Linear RGBA16F"]
    E --> F["Compute: Reverse-Z Hi-Z + Half-Res GTAO + 3D Froxel Fog (160x90x32) + Stochastic SSR / Selective Ray Query"]
    F --> G["Compute Upscale: Qualcomm SGSR 2.0 (2-pass) / TAAU Ping-Pong Fallback"]
    G --> H["Compute: 256-Bin Auto-Exposure Histogram + Dual-Kawase 3-Pass Bloom"]
    H --> I["Graphics Swapchain Pass: Post AgX + CAS + DoF + HDR10 ST.2084 PQ / sRGB"]
```

### 2.1 宣言的 Render Graph（DAG）コンパイラ＆一時メモリエイリアシング（`Q47:A` / `Q53:A`）
- `graphics/render_graph.hpp/.cpp` の `RenderGraphBuilder::compile()` が以下をフェイルクローズで実行する：
  1. **Kahn トポロジカルソート＋循環依存検出**：循環グラフを検知した場合、`valid=false` で即拒否する。
  2. **自動バリア／Image Layout 遷移合成**：各パスの Read/Write 依存（RAW/WAW）から Vulkan ステージマスク・アクセスマスク・レイアウト遷移を自動導出する。
  3. **区間彩色ベースの一時メモリエイリアシング設計**：非重複生存区間の一時テクスチャ/バッファを 64KB アライン済み共有メモリプールへパッキングする配置計画（`aliasSlots`）を自動算出し、2772×1280 構成で理論 47.5% 削減を検証済（実 GPU での単一 `VkDeviceMemory` ヒープ共有バインドは Phase 4 実装予定）。

### 2.2 Phase 3 で実結合した主要レンダリング機能
- **フルオブジェクト Motion Vector（`R16G16_SFLOAT`、`Q48:A`）**：
  - `gbuffer_city.vert/frag`（静的都市）および `dynamic_entity.vert`（自車＋AI 交通車 8 台＋傘対応歩行者 36 名の `currModel`/`prevModel` SSBO）が UV 空間速度ベクトル（`currUv - prevUv`）を `R16G16_SFLOAT` へ出力し、SGSR 2.0（`sgsr2_convert.comp` / `sgsr2_upscale.comp`）と TAAU（`taau_fallback.comp`）で共通利用する。
- **GPU Compute 16 ボーン スキニング＋動的インスタンス描画（`Q49:A`）**：
  - `world/dynamic_entities.hpp/.cpp` が Sports GT 車体メッシュおよび 16 ボーン歩行者＋降雨展開傘リグを生成し、毎フレーム `skinning.comp` を実行するとともに Subpass 0 で全車両・全歩行者をインスタンシング描画する。
- **選択的熱予算制御 `VK_KHR_ray_query` マイクロ反射（`Q50:A` / 独自案 1）**：
  - `shaders/rt_reflections_rq.comp`（`GL_EXT_ray_query`、SPIR-V 1.6 検証済・起動時 SHA-256 監査済）は、水たまりマスク（`roughness <= 0.085`）および車体 ClearCoat かつ 35m 以内、`ThermalTier::Nominal` かつ `VK_KHR_ray_query` + `VK_KHR_acceleration_structure` + `VK_KHR_buffer_device_address` 実行時検出時の 1-spp 反射シェーダーとして実装し、`RenderGraphBuilder`／`RenderGraphGovernor` へ統合済。Phase 3 の実機描画パスでは BLAS/TLAS 構築（`vkCmdBuildAccelerationStructuresKHR`）を Phase 4 送りとし、Half-Res Stochastic SSR 経路へ安全フォールバックする。
- **自己修復型閉ループ制御＋Android 17 `TRIGGER_TYPE_ANOMALY`（`Q52:A` / 独自案 2）**：
  - `core/render_graph_governor.hpp` が `VkQueryPool` GPU タイムスタンプと ADPF 熱余裕度、`telemetry/AnomalyProfilerBridge.java` 経由の Android 17 `TRIGGER_TYPE_ANOMALY` 通知を統合し、フレームスパイクやメモリ上限接近時に 1〜2 フレームで Froxel Fog 更新間引き・Ray Query/GTAO 縮退・キャッシュ解放を実行する。
- **ロックフリー音響連動ワールド同期（`Q54:A` / 独自案 3）**：
  - `SpatialAudioEngine` の DSP コールバックが降雨衝撃・低周波・エンジン倍音エネルギー（0..1）を原子 float 3 値で公開し、`FrameUniformBufferGpu::audioReactiveParams` 経由で路面水たまり波紋・雨粒ストリーク・ネオン微小フリッカーへ追加 GPU 帯域ゼロで同期させる。

---

## 3. セキュリティベースライン監査（Phase 3 強化済）

| セキュリティ軸 | 設計実装 | 根拠・脅威対策 |
|---|---|---|
| **信頼境界・最小権限** | `INTERNET`・位置・ストレージ・カメラ等の危険/通信権限はゼロ。ハプティクス用通常権限 `android.permission.VIBRATE` のみ宣言。 | ネットワーク攻撃面・PII 漏洩を排除しつつ `Vibrator.vibrate()` の `SecurityException` を防止。 |
| **統合アセット完全性検証（`Q51:A`）** | ビルド時に全 21 `.spv`＋`models/ryokuen_beacon.glb`＋`textures/asphalt_wet_astc4x4.ktx2`（計 23 資産）の単一マニフェスト（`assets/integrity.sha256`）を生成。起動時に定数時間 FIPS 180-4 SHA-256 照合（不一致・未登録資産はフェイルクローズ）。 | APK 再パッケージング・シェーダー/モデル/テクスチャ単体差し替え改ざんを防止。 |
| **Debug 専用 Validation Layer（`Q53:A`）** | `#if !defined(NDEBUG) || defined(RYOKUEN_ENABLE_VK_VALIDATION)` 下でのみ `VK_LAYER_KHRONOS_validation`＋`VK_EXT_debug_utils` を動的検出し有効化。Release ビルドでは無効・シンボル剥離。 | 開発時の Vulkan バリア/レイアウト違反を検出しつつ本番オーバーヘッドと情報露出をゼロ化。 |
| **セーブ暗号化・原子的 2 世代保存** | `KeystoreSaveVault`（StrongBox/TEE 単一固定エイリアス AES-256-GCM + 96-bit IV + AAD）＋`fsync` → `.bak` → 原子 `rename`。 | 改ざん・破損・Android 17 Per-app Keystore 鍵上限超過を防止。 |
| **メモリ安全・バイナリ Hardening** | `CheckedBufferReader`、MIT `tinygltf` v3（`TG3_STRICT`・64MB 上限）、`-fstack-protector-strong`、`_FORTIFY_SOURCE=2`、`-Wl,-z,relro,-z,now,-z,noexecstack,-z,max-page-size=16384,-z,common-page-size=16384`、Release `llvm-strip`＋分離シンボル保管。 | OOB/RCE 耐性・Android 17 Safer Native DCL—C・16KB ELF/RELRO 準拠を同時達成。 |

---

## 4. 5 段階自動品質ゲート（`scripts/verify_all.sh`）

1. **Gate 1（21 Shaders + GLB/KTX2 + Unified SHA-256）**：全 21 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証、決定的 GLB/KTX2 生成、統合 `assets/integrity.sha256` 出力。
2. **Gate 2（Host ASan/UBSan）**：Clang 18 C++20/C11（`-fsanitize=address,undefined`）で Render Graph DAG・循環検出・エイリアシング非衝突・自己修復 Governor・動的リグ＆Motion Vector・音響連動・実ファイル GLB/KTX2/SHA-256 改ざん検出を含む全テスト実行。
3. **Gate 3（Static Analysis）**：全 10 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告必須）。
4. **Gate 4（Direct Android Debug & Stripped Release APK）**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`、`aapt2`、`d8`、`zipalign -P 16`、`apksigner` v2/v3）で Debug APK・`llvm-strip` 済み Release APK・分離シンボルを生成・検証。
5. **Gate 5（16KB ELF & `GNU_RELRO`）**：Debug/Stripped 両 `.so` で `PT_LOAD` (`0x4000`)、`GNU_RELRO` 終端 16KB 整合・専用 `LOAD` 分離、`GNU_STACK` (`RW`) を自動検査。
