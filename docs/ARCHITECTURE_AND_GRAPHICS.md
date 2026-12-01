# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 2）

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.2.0-phase2`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（スライス型 GPU アーキテクチャ、スライス毎専用メモリ、公式対応 API：**Vulkan 1.3** / OpenGL ES 3.2 / OpenCL 2.0 FP）
- **Snapdragon Elite Gaming 機能**：ハードウェアアクセラレーテッド・レイトレーシング（GI 対応）、Snapdragon Game Super Resolution 2.0（SGSR 2、BSD-3-Clause）、Adreno Frame Motion Engine 2.0、Qualcomm Adaptive Performance Engine
- **メモリ・ストレージ**：12GB LPDDR5X RAM / 256GB・512GB UFS 4.1
- **ディスプレイ**：6.83 インチ 1.5K AMOLED、**2772 × 1280**（447 PPI）、最大 120Hz、DCI-P3、680 億色、Dolby Vision / HDR10+、通常 700 nits / HBM 1700 nits / ピーク 3200 nits（25% APL）
- **入力・センサー**：480Hz タッチ（Game Turbo 時 2560Hz 瞬間）、X 軸リニア振動モーター、ジャイロスコープ、加速度計、電子コンパス
- **個別 Vulkan 拡張サポート詳細（`VK_EXT_mesh_shader` / `VK_KHR_dynamic_rendering_local_read` / `VK_KHR_ray_query` 等の Adreno 825 実機値）**：`[未確認/不明]`（起動時 `VulkanCapabilityProbe` による動的機能検出＋安全フォールバックを必須設計とする）

### 1.2 対象 OS・SDK・ツールチェーン要件（`[確認済]`）
- **Android 16（API 36）**：エッジトゥエッジ強制、大画面（`sw >= 600dp`）での向き・リサイズ制限無視、`VibrationEffect.BasicEnvelopeBuilder` 導入（`https://developer.android.com/about/versions/16/behavior-changes-16`、更新 2026-10-28；ローカル `platforms/android-36/android.jar` で `BasicEnvelopeBuilder` API 実在確認済）。
- **Android 17（API 37）**：
  - **App memory limits / App memory runtime limits**：端末総 RAM に基づく厳格なアプリメモリ上限を強制、超過時クラッシュ。
  - **Per-app keystore limits**：アプリごとの Keystore 鍵生成数上限を導入（超過時例外）。
  - **Safer Native DCL—C**：動的ネイティブコードロードの改ざん防止要件。
  - **Background audio hardening**：不可視状態・非フォアグラウンドサービス時の音声再生を制限（`onPause` 時の AAudio ストリーム即停止を必須実装）。
  - **Large screen resizability opt-out 廃止**：`sw >= 600dp` でオプトアウト不可。
  - **PQC APK Signing（v3.2）**：古典署名（RSA/EC）＋耐量子暗号（ML-DSA）ハイブリッド署名。既存古典鍵の単純再利用は不可で新規ハイブリッド鍵運用が必須。ローカル `build-tools;36.0.0` の `apksigner` は v2/v3/v3.1/v4 まで対応（v3.2 は Build-Tools 37+ 導入時に切替）。
  - 出典：`https://developer.android.com/about/versions/17/summary`（更新 2026-11-09）、`https://developer.android.com/about/versions/17/release-notes`
- **16KB メモリページサイズ対応**：Android 15（API 35）以上をターゲットとする Google Play 配布アプリは 64-bit 端末向け 16KB ページサイズ対応が必須（2027-02-01 以降、未対応アップデート不可）。ELF `PT_LOAD` 16KB アライメント（`0x4000`）、`GNU_RELRO` 終端 16KB アライメント、および `zipalign -P 16` が必要（`https://developer.android.com/guide/practices/page-sizes`、更新 2026-11-30）。
- **Android NDK r30 LTS**（`30.0.16248370`）：2026 年 LTS リリース（`https://developer.android.com/ndk/downloads`、更新 2026-09-08）。
- **Android Vulkan Profile 2025（AVP 2025）**：`A2B10G10R10`、`B10G11R11_UFLOAT`、`VK_KHR_vulkan_memory_model`、`VK_KHR_shader_float_controls`、`VK_EXT_host_query_reset` を含む標準プロファイル（`https://developer.android.com/ndk/guides/graphics/android-vulkan-profile`、更新 2026-03-06）。
- **ADPF Thermal API 制約**：`AThermal_getThermalHeadroom()` は **10 秒以上の間隔・単一スレッド** で呼び出す必要がある（高頻度・マルチスレッド呼出時は `NaN` を返す仕様）。`getCurrentThermalStatus()` が `THERMAL_STATUS_NONE` のままでも `getThermalHeadroom()` 値（0.85 Light / 0.95 Moderate / >1.0 Severe）によるヒューリスティック併用が公式推奨（`https://developer.android.com/games/optimize/adpf/thermal`、更新 2026-02-26）。

---

## 2. Phase 2 グラフィックレンダリングパイプライン設計（TBDR 最適化・全 19 SPIR-V 1.6 シェーダー）

```mermaid
flowchart LR
    A["CPU ECS + Vehicle + Crowd AI"] --> B["Compute: Skinning + GPU Cull"]
    B --> C["4-Cascade CSM Depth Array (1024x1024x4)"]
    C --> D["Subpass 0: Compact G-Buffer + 3D Interior Mapping"]
    D --> E["Subpass 1: Tile-Local Deferred PBR + Rotated PCF + Neon GI"]
    E --> F["Compute Slot: Hi-Z + Half-Res GTAO + Stochastic SSR + Sky LUT + Froxel Fog"]
    F --> G["Temporal Upscale Slot: SGSR 2.0 (BSD-3) / TAAU Fallback"]
    G --> H["Post: Dual-Kawase Bloom + 256-Bin Exposure + Selective DoF + AgX + HDR10 PQ"]
    H --> I["Native-Res 2D HUD Overlay + Frame Pacing"]
```

### 2.1 モバイル TBDR（Tile-Based Deferred Rendering）帯域最適化
- **Subpass 融合によるオンチップ完結**：
  - G-Buffer アタッチメント（RT0 / RT1 / RT2 / Depth）は `VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT` で生成し、`VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT` が利用可能な GPU では物理 DRAM を確保せず Adreno のオンチップ GMEM（タイルメモリ）のみで完結させる。
  - Subpass 0（Geometry）と Subpass 1（Lighting）を `VK_DEPENDENCY_BY_REGION_BIT` で接続し、フレームバッファ全体への DRAM ライトバックを回避する。
  - **ライブ 4-Cascade CSM レンダーパス**：`VulkanRenderer` は `1024x1024 × 4 layers` の `D32_SFLOAT` シャドウマップ配列を事前パスで描画（`shadow_csm.vert` + `CsmCalculator` の Practical Split & テクセルグリッド安定化）し、Subpass 1（`deferred_lighting.frag`）で 8-tap 回転ポアソン PCF とカスケード境界ブレンドを実行する。Thermal 状態が `Severe` に達した場合は `ThermalAtmosphereDirective` により CSM 更新を抑制し、海霧・スコール演出へ自然に切り替える。

### 2.2 採用した 3 つの独自アーキテクチャ（Phase 2 実装）
1. **タイル完結 3D Interior Mapping + 動的ネオン放射輝度**：
   - `shaders/gbuffer_city.frag` の窓・ガラスマテリアルにおいて、ジオメトリ増加ゼロで視線レイと仮想室ボックスの解析的交差計算（床・天井・奥壁・側壁・ブラインド・室内照明のランダム点灯）を実行し、G-Buffer の `RT2`（HDR Emissive）へ直接出力する。
2. **Thermal-Adaptive Atmosphere（熱余裕度連動・物語的大気演出）**：
   - `core/thermal_governor.hpp` の `ThermalAtmosphereDirective` が ADPF 熱余裕度（`Nominal` / `Light` / `Moderate` / `Severe`）に応じて、視程距離・海霧濃度・降雨スコール強度・CSM 有効化・DRS スケールを連続制御する。熱スロットリング時の描画距離短縮を「緑園湾の濃霧・豪雨接近」という世界観表現と一致させる。
3. **Qualcomm SGSR 2.0（BSD-3-Clause）Vulkan 1.3 移植＋TAAU フォールバック**：
   - 上流 `SnapdragonGameStudios/snapdragon-gsr`（SHA `d926f074bcb9d714e179f1ce0fcb9ee2eeb5074e`）の OpenGL ES 3.20 コンピュートシェーダーを、バインディング番号重複を解消した Vulkan 1.3 GLSL 460（`shaders/sgsr2_convert.comp`, `shaders/sgsr2_upscale.comp`）へ移植し、軽量 `shaders/taau_fallback.comp` と共に SPIR-V 1.6 検証済。

### 2.3 Compact G-Buffer レイアウト（合計 128-bit/px、AVP 2025 準拠）
| Attachment | Vulkan Format | 格納データ |
|---|---|---|
| `RT0` | `VK_FORMAT_R8G8B8A8_UNORM` | `RGB`: BaseColor, `A`: Metallic |
| `RT1` | `VK_FORMAT_A2B10G10R10_UNORM_PACK32` | `RG` (20-bit): Octahedral World Normal, `B` (10-bit): Perceptual Roughness, `A` (2-bit): Material Shading Model |
| `RT2` | `VK_FORMAT_B10G11R11_UFLOAT_PACK32` | `RGB`: HDR Emissive / 3D Interior Radiance / Wetness Specular Boost |
| `Depth` | `VK_FORMAT_D32_SFLOAT` | **Reverse-Z**（Near = `1.0`, Far = `0.0`、`VK_COMPARE_OP_GREATER_OR_EQUAL`） |

### 2.4 全 19 SPIR-V 1.6 シェーダー構成（全件 `glslangValidator` + `spirv-val` 検証済）
- **アクティブ Vulkan パイプライン統合済**：`gbuffer_city.vert/frag`、`deferred_lighting.vert/frag`、`post_agx_hdr.vert/frag`、`shadow_csm.vert`（7 本）
- **Phase 2 検証済コンピュートシェーダー群（Phase 3 レンダーグラフ結合対象）**：`gpu_cull.comp`、`skinning.comp`、`gtao_halfres.comp`、`hiz_downsample.comp`、`ssr_stochastic.comp`、`sky_lut.comp`、`volumetric_fog.comp`、`sgsr2_convert.comp`、`sgsr2_upscale.comp`、`taau_fallback.comp`、`bloom_kawase.comp`、`auto_exposure_hist.comp`（12 本）

---

## 3. シミュレーション・アセット・オーディオ・ハプティクス基盤（Phase 2 実装）

- **厳格アセットローダー（`assets/asset_loader.hpp/.cpp`）**：
  - SHA 固定の MIT `tinygltf` v3（`syoyo/tinygltf` commit `1a86212a13e5e863d7ce72f88c3dc2987351c492`、C11 メモリ完結・ファイルシステム読取無効・`TG3_STRICT`・インデックス/範囲検証有効・64MB メモリ予算上限・32MB 単一確保上限）および KTX2/ASTC（4x4/6x6/8x8 LDR）ヘッダ境界検証器を統合。
- **車両物理＆コックピットテレメトリ（`world/vehicle_physics.hpp/.cpp`）**：
  - 4 輪サスペンション荷重移動（縦/横ウェイトトランスファー）＋降雨濡れ連動 Pacejka Magic Formula（乾燥路面 μ=1.06 → 豪雨 μ=0.58）＋6 速 AT ギア・RPM・横 G・ドリフト/ABS 判定・右ハンドル視点算出。
- **空間ハッシュ群衆＆交通 AI（`world/crowd_traffic_ai.hpp/.cpp`）**：
  - 2D 空間ハッシュグリッド、交差点信号 FSM（南北/東西青・黄遷移）、降雨時の歩行者傘展開、距離別 3 段階 LOD 更新（30Hz / 10Hz / 2Hz）。
- **低遅延 3D 空間オーディオ（`audio/spatial_audio_engine.hpp/.cpp`）**：
  - NDK `libaaudio.so` 直結（`minSdk=35` のためレガシー OpenSL ES 非同梱）、ロックフリー原子スナップショットによる 3D ILD・ドップラー効果・降雨環境音・エンジン RPM 合成・ゾーン別残響（屋外/高架下エコー/車内）。`MainActivity.onPause()` で `nativeSetAudioActive(false)` を即実行し、Android 17 Background audio hardening に適合。
- **Android 16 触覚フィードバック（`haptics/HapticsEngine.java`）**：
  - Android 16（API 36）`Vibrator.areEnvelopeEffectsSupported()` による実行時プローブのうえ、`VibrationEffect.BasicEnvelopeBuilder` による連続波形エンベロープ（車両加速/ドリフト/着地/路面衝撃）を実行。非対応端末向け `createOneShot` フォールバックおよび `SecurityException`/`RuntimeException` フェイルセーフ捕捉を実装。

---

## 4. セキュリティベースライン監査（Phase 2 強化済）

| セキュリティ軸 | 設計実装 | 根拠・脅威対策 |
|---|---|---|
| **信頼境界・最小権限** | `AndroidManifest.xml` は `INTERNET`・位置情報・ストレージ・カメラ等の危険権限・通信権限を一切付与せず、ハプティクス用の通常ハードウェア権限 `android.permission.VIBRATE` のみを宣言。 | ネットワーク攻撃面・PII 漏洩・MITM リスクを構造的に排除しつつ、`Vibrator.vibrate()` の `SecurityException` を防止。 |
| **起動時アセット完全性検証** | ビルド時に全 19 `.spv` の SHA-256 マニフェスト（`assets/shaders/integrity.sha256`）を生成。起動時に `core/asset_integrity.hpp` の FIPS 180-4 SHA-256 実装で全シェーダーを照合し、不一致・欠落時はフェイルクローズ。 | APK 再パッケージング・シェーダー改ざん・破損バイナリ実行を防止。 |
| **セーブ暗号化・原子的 2 世代保存** | `KeystoreSaveVault` にて StrongBox/TEE 単一固定エイリアス鍵（AES-256-GCM + 96-bit ランダム IV + AAD）＋一時ファイル `fsync` → `.bak` 退避 → 原子 `rename`。 | 改ざん・不正読取・クラッシュ破損を防止。Android 17 Per-app Keystore 上限に適合。 |
| **ネイティブメモリ安全** | `CheckedBufferReader`、`tinygltf` v3 厳格メモリ予算＆インデックス/範囲検証、RAII 徹底、DCL/動的スクリプト全面禁止。 | 不正 glTF/KTX2/セーブバイナリによる OOB/RCE 防止、Android 17 Safer Native DCL—C に適合。 |
| **Release バイナリ Hardening & 配布分離** | `-fstack-protector-strong`、`_FORTIFY_SOURCE=2`、`-Wl,-z,relro,-z,now`、`-Wl,-z,noexecstack`、`-Wl,-z,max-page-size=16384`、`-Wl,-z,common-page-size=16384`。Release ビルドで `llvm-strip --strip-unneeded` 適用および `build/direct-apk/symbols/libryokuen_engine.so.debug` へのデバッグシンボル分離退避。 | 攻撃面・リバースエンジニアリング露出・APK サイズ削減と 16KB ELF/RELRO 厳格整合、クラッシュ解析（シンボル化）を両立。 |
| **サプライチェーン・SBOM・CVE 管理** | サードパーティ依存は SHA 固定の 2 件（MIT `tinygltf` v3、BSD-3-Clause `SGSR 2.0`）のみ。`glslang`（過去 `CVE-2025-3010`）はオフラインビルド時のみ使用。CycloneDX 1.5 SBOM（`sbom/ryokuen-horizon.cdx.json` v3）に全 SHA-256 とライセンスを記録。 | 推移的脆弱性混入・コピーレフト汚染・サプライチェーン改ざんを防止。 |

---

## 5. システム非機能設計・5 段階自動品質ゲート（`scripts/verify_all.sh`）

1. **Gate 1（Shader + SHA-256）**：全 19 GLSL シェーダーの `glslangValidator`（Vulkan 1.3 / SPIR-V 1.6）コンパイル＋`spirv-val` 厳格検証＋`integrity.sha256` 生成。
2. **Gate 2（Host ASan/UBSan）**：Clang 18 C++20/C11 ビルド（`-fsanitize=address,undefined`）＋コア・CSM・SHA-256・glTF/KTX2 異常系・Pacejka 車両物理・群衆 AI・3D オーディオの全ユニット/セキュリティテスト実行。
3. **Gate 3（Static Analysis）**：全 8 C++ コアソースに対する `clang-tidy --warnings-as-errors='*'`（0 警告必須）。
4. **Gate 4（Direct Android Debug & Stripped Release APK）**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac -Xlint:all -Werror`、`aapt2`、`d8`、`zipalign -P 16`、`apksigner` v2/v3）による Debug APK＋`llvm-strip` 適用 Release APK＋分離デバッグシンボル（`symbols/libryokuen_engine.so.debug`）ビルド・署名検証。
5. **Gate 5（16KB ELF Page-Size & GNU_RELRO）**：`llvm-readelf` による Debug `.so` および Stripped Release `.so` 両方の `PT_LOAD` (`0x4000`)・`GNU_RELRO` 終端 16KB 整合・`GNU_STACK` (`RW`) 自動検査。

---

## 6. 前提条件・隠れたコスト・撤退／移行条件

- **前提条件**：Phase 2 時点で 19 本の全シェーダーは SPIR-V 1.6 検証済だが、コンピュート群（GTAO / SSR / Hi-Z / SGSR 2.0 / Sky LUT / Froxel Fog / Bloom / Auto-Exposure / Skinning）の Vulkan レンダーグラフ実結合（Descriptor Set・Barrier・Ping-Pong 画像管理）は Phase 3 で実装する。また POCO F7 実機での GPU フレームタイム・熱挙動・Adreno 825 拡張プロファイルは `[未確認/不明]` であり実機計測が必須。
- **隠れたコスト**：19 パス級カスタム Vulkan レンダーグラフは、Adreno/Mali/Immortalis 間のドライバ同期バグ・バリア欠落・パイプラインキャッシュ肥大・実機検証工数が継続的に発生する。さらに Android 17 PQC v3.2 署名へ移行する際、新規ハイブリッド署名鍵の発行・鍵管理（HSM/Play App Signing）切替が必要となる。
- **撤退・移行条件**：
  - Phase 3 実機プロファイリング（Android GPU Inspector / RenderDoc）で 30fps（33.3ms）維持にコンピュート総コストが 14ms を超過する場合は、SSR/Froxel Fog をハーフ〜クォーター解像度固定またはオフにし、SGSR 2.0 入力解像度スケール（0.67–0.75）へ優先縮退する。
  - アーティスト協業・大規模レベル制作へ移行し自社 Vulkan レンダーグラフ保守がボトルネック化する場合は、整備済の glTF 2.0 / KTX2 / C++20 物理・AI モジュールを保ったまま Godot 4（GDExtension）または Unreal Engine 5（Mobile Vulkan）へ段階移行する。
