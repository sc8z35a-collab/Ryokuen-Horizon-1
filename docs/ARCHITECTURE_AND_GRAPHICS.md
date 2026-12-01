# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`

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
- **個別 Vulkan 拡張サポート詳細（`VK_EXT_mesh_shader` / `VK_KHR_dynamic_rendering_local_read` 等の Adreno 825 実機値）**：`[未確認/不明]`（`vulkan.gpuinfo.org` 等で単体公開プロファイルを未確認のため、起動時 `VulkanCapabilityProbe` による動的機能検出＋安全フォールバックを必須設計とする）

### 1.2 対象 OS・SDK・ツールチェーン要件（`[確認済]`）
- **Android 16（API 36）**：エッジトゥエッジ強制、大画面（`sw >= 600dp`）での向き・リサイズ制限無視（`https://developer.android.com/about/versions/16/behavior-changes-16`、更新 2026-10-28）。
- **Android 17（API 37）**：
  - **App memory limits / App memory runtime limits**：端末総 RAM に基づく厳格なアプリメモリ上限を強制、超過時クラッシュ。
  - **Per-app keystore limits**：アプリごとの Keystore 鍵生成数上限を導入（超過時例外）。
  - **Safer Native DCL—C**：動的ネイティブコードロードの改ざん防止要件。
  - **Background audio hardening**：不可視状態・非フォアグラウンドサービス時の音声再生を制限。
  - **Large screen resizability opt-out 廃止**：`sw >= 600dp` でオプトアウト不可。
  - **PQC APK Signing**：耐量子暗号署名鍵による APK 署名対応。
  - 出典：`https://developer.android.com/about/versions/17/summary`（更新 2026-11-09）
- **16KB メモリページサイズ対応**：Android 15（API 35）以上をターゲットとする Google Play 配布アプリは 64-bit 端末向け 16KB ページサイズ対応が必須（2027-02-01 以降、未対応アップデート不可）。AGP 8.5.1+、ELF 16KB アライメント（`max-page-size=16384`）および GNU_RELRO 16KB アライメントが必要（`https://developer.android.com/guide/practices/page-sizes`、更新 2026-11-30）。
- **Android NDK r30 LTS**（`30.0.16248370`）：2026 年 LTS リリース（`https://developer.android.com/ndk/downloads`、更新 2026-09-08）。16KB ページサイズ・ELF アライメントに標準対応。
- **Android Vulkan Profile 2025（AVP 2025）**：`A2B10G10R10`、`B10G11R11_UFLOAT`、`VK_KHR_vulkan_memory_model`、`VK_KHR_shader_float_controls`、`VK_EXT_host_query_reset` を含む標準プロファイル（`https://developer.android.com/ndk/guides/graphics/android-vulkan-profile`、更新 2026-03-06）。
- **ADPF Thermal API 制約**：`AThermal_getThermalHeadroom()` は **10 秒以上の間隔・単一スレッド** で呼び出す必要がある（高頻度・マルチスレッド呼出時は `NaN` を返す仕様）。`getCurrentThermalStatus()` が `THERMAL_STATUS_NONE` のままでも `getThermalHeadroom()` 値（0.85 Light / 0.95 Moderate / >1.0 Severe）によるヒューリスティック併用が公式推奨（`https://developer.android.com/games/optimize/adpf/thermal`、更新 2026-02-26）。

---

## 2. グラフィックレンダリングパイプライン設計（TBDR 最適化）

```mermaid
flowchart LR
    A["CPU ECS + Job Prep"] --> B["Compute GPU Culling (Frustum/LOD)"]
    B --> C["Subpass 0: Compact G-Buffer (On-Chip Tile Memory)"]
    C --> D["Subpass 1: Tile-Local Deferred PBR + Sky + Fog"]
    D --> E["Temporal Resolve / DRS Upscale (TAAU / SGSR2 Slot)"]
    E --> F["Post-Process: EV Exposure + AgX + HDR10 PQ / sRGB"]
    F --> G["Native-Res 2D HUD Overlay + Frame Pacing"]
```

### 2.1 モバイル TBDR（Tile-Based Deferred Rendering）帯域最適化
- **Subpass 融合によるオンチップ完結**：
  - G-Buffer アタッチメント（RT0 / RT1 / RT2 / Depth）は `VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT` で生成し、`VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT` が利用可能な GPU では物理 DRAM を確保せず Adreno のオンチップ GMEM（タイルメモリ）のみで完結させる。
  - Subpass 0（Geometry）と Subpass 1（Lighting）を `VK_DEPENDENCY_BY_REGION_BIT` で接続し、フレームバッファ全体への DRAM ライトバックを回避する。
  - 起動時プローブで `VK_KHR_dynamic_rendering_local_read` が有効な場合は、Phase 2 で Dynamic Rendering Local Read パスへ切り替え可能な抽象インターフェースを備える。

### 2.2 Compact G-Buffer レイアウト（合計 128-bit/px、AVP 2025 準拠）
| Attachment | Vulkan Format | 格納データ |
|---|---|---|
| `RT0` | `VK_FORMAT_R8G8B8A8_UNORM` | `RGB`: BaseColor（リニア変換前 sRGB/P3 係数）, `A`: Metallic |
| `RT1` | `VK_FORMAT_A2B10G10R10_UNORM_PACK32` | `RG` (20-bit): Octahedral World Normal, `B` (10-bit): Perceptual Roughness, `A` (2-bit): Material Shading Model（0: Standard, 1: ClearCoat, 2: Subsurface, 3: Wet Asphalt） |
| `RT2` | `VK_FORMAT_B10G11R11_UFLOAT_PACK32` | `RGB`: HDR Emissive / Wetness Specular Boost |
| `Depth` | `VK_FORMAT_D32_SFLOAT` | **Reverse-Z**（Near = `1.0`, Far = `0.0`、`VK_COMPARE_OP_GREATER_OR_EQUAL`）により遠距離 1.5km 超の深度精度を確保 |

### 2.3 拡張マルチレイヤー PBR・大気・HDR10/AgX
- **BRDF**：マルチスキャタリング近似付き GGX Specular + Disney Diffuse + ClearCoat 第2鏡面層（車体・ガラス用）+ Wrap Subsurface（植生・人物皮膚用）+ 動的路面濡れモデル（`rainWetness` 連動で Albedo 暗化、水たまりマスクによる Roughness 0.04 化・波紋法線摂動・鏡面反射増強）。
- **物理大気散乱＆ボリュメトリックフォグ**：太陽仰角・方位角に連動した Rayleigh/Mie 散乱空色、距離・高度依存の指数フォグおよび前方散乱ハロー、夜間高輝度ネオン・ナトリウム街灯クラスター。
- **トーンマッピング＆広色域出力**：
  - 物理 EV 自動露出＋**AgX トーンマッピング**（高彩度ネオンの白飛び・色相シフトを抑制）。
  - 起動時スワップチェーンプローブにより、`VK_COLOR_SPACE_HDR10_ST2084_EXT`（`A2B10G10R10_UNORM`）対応端末では ST.2084 PQ HDR10 出力、非対応環境では sRGB 出力へ自動適合する。
- **フレームレート＆熱制御（Q6:A / Q17:A）**：
  - 既定ターゲット：高画質 30fps ロック（33.3ms 予算）＋60fps パフォーマンスモード切替。
  - `ThermalGovernor` が 10 秒間隔で `AThermal_getThermalHeadroom()` をポーリングし、ヒステリシス制御で DRS 解像度スケール（1.00 → 0.85 → 0.72 → 0.62）、GI/シャドウ品質、描画距離を予防調整する。

---

## 3. セキュリティベースライン監査（Q22:A〜Q26:A 準拠）

| セキュリティ軸 | 設計実装 | 根拠・脅威対策 |
|---|---|---|
| **信頼境界・最小権限** | `AndroidManifest.xml` に `INTERNET`・位置情報・ストレージ・カメラ権限を一切付与しないオフライン完結構成。外部アセット読込はアプリ専用領域に限定。 | ネットワーク攻撃面・PII 漏洩・不正通信・MITM リスクを構造的に排除。 |
| **セーブ暗号化・完全性** | `KeystoreSaveVault` にて Android Keystore（StrongBox 優先、未対応時 TEE）に**単一固定エイリアス鍵**（AES-256-GCM）を作成。セーブ毎に 96-bit ランダム IV + AAD（スキーマ版・スロットID）を付与。 | 改ざん・不正読取防止。Android 17 の Per-app Keystore 鍵数上限（`[確認済]`）を回避。 |
| **原子的保存・破損耐性** | 一時ファイル書込 → `fsync` → 既存を `.bak` 退避 → 原子 `rename` の 2 世代ローテーション。タグ検証失敗・破損時は `.bak` へ自動フォールバック（フェイルセーフ）。 | クラッシュ・電池切れ・LMK 強制終了時のセーブ破損を防止。 |
| **ネイティブメモリ安全** | C++20 `CheckedBufferReader`（`std::span<const std::byte>`、整数オーバーフロー・境界外読取の全件拒否）、RAII 徹底、動的コードロード（DCL）/任意スクリプト実行を完全排除。 | 不正 glTF/KTX2/セーブバイナリによる OOB/RCE 防止、Android 17 Safer Native DCL—C に適合。 |
| **コンパイラ Hardening** | `-fstack-protector-strong`、`_FORTIFY_SOURCE=2`、`-Wl,-z,relro,-z,now`、`-Wl,-z,noexecstack`、`-Wl,-z,max-page-size=16384`、Release でシンボル自動剥離・デバッグログ無効化。 | バイナリ悪用耐性強化＋16KB ページサイズ/RELRO 整合性（`[確認済]`）を同時達成。 |
| **サプライチェーン・CVE** | Phase 1 ネイティブコアは外部 C/C++ サードパーティ依存ゼロで構築。`glslang`（過去 `CVE-2025-3010` 確認済）はビルド時オフライン検証のみに使用しランタイム非同梱。CycloneDX SBOM（`sbom/ryokuen-horizon.cdx.json`）で全構成要素とライセンスを管理。 | 推移的依存の脆弱性混入およびコピーレフト汚染を防止。 |

---

## 4. システム非機能設計・品質ゲート（Q27:A〜Q32:A 準拠）

- **メモリ予算管理（Android 17 App Memory Limits 対応）**：
  - `MemoryBudgetManager` により、システム総 RAM の最大 45%（12GB 端末で上限 5.4GB、Phase 1 垂直スライス実運用上限 768MB）をハードキャップとし、カテゴリ別プール（Geometry / Textures / RenderTargets / StreamingCache / GameplayECS）を追跡。
  - `onTrimMemory(level)` 受信時に段階的退避（Cache → Mip Bias 増加 → 非可視セル解放）を実行。
- **並列・耐障害性**：
  - データ指向 ECS（世代インデックス付きハンドルによる UAF 防止）。
  - `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` の自動スワップチェーン再構築（Android 16/17 の大画面リサイズ・折り畳み・分割画面対応）。
  - `VK_ERROR_DEVICE_LOST` 検知時の安全リソース解放・品質縮退再初期化フック。
- **可観測性**：
  - `FrameTelemetry` による直近 300 フレームの p50 / p95 / p99 フレーム時間、GPU パス別時間、VRAM/RAM 使用量、Thermal Headroom のリアルタイム集計および JSON/CSV エクスポート。
- **自動品質ゲート（`scripts/verify_all.sh`）**：
  1. 全 GLSL シェーダーの `glslangValidator`（Vulkan 1.3 / SPIR-V 1.6）コンパイル＋`spirv-val` 厳格検証
  2. ホスト C++20 コア＋セキュリティ境界テストの Clang-18 **ASan + UBSan** ビルド＆全件実行
  3. `clang-tidy` 静的解析
  4. Android NDK r30 LTS + Gradle APK ビルド＆`llvm-readelf` による **16KB ELF アライメント (`0x4000`) / `GNU_RELRO` 自動検査**

---

## 5. 前提条件・隠れたコスト・撤退／移行条件

- **前提条件**：Phase 1 は単一開発工程でビルド・自動検証まで完遂可能な高密度プロシージャル垂直スライスであり、商用 AAA 規模の数百名体制による手制作 3D アセット・フルボイス収録は含まない（外部 glTF 2.0 / KTX2 差し替えインターフェースを前提とする）。
- **隠れたコスト**：カスタム Vulkan エンジンは、複数 SoC（Adreno / Mali / Immortalis / Xclipse）での実機ドライバ差異検証、PSO キャッシュ管理、レンダーパス保守に継続的エンジニアリング工数を要する。
- **撤退・移行条件**：
  - 大規模アーティストチームによるレベルエディタ・シネマティック制作が主目的へ移行し、C++ カスタムレンダラー保守コストが開発速度を上回る場合は、設計済みのデータ仕様（glTF 2.0 / KTX2 / 都市セルJSON）を維持したまま Godot 4（GDExtension）または Unreal Engine 5（Mobile Vulkan）へ移行する。
  - 実機プロファイリング（Android GPU Inspector / RenderDoc）で 30fps 持続時の Thermal Headroom が 10 分以内に `>= 0.95` へ到達する場合は、DRS 下限拡大（0.62）と SGSR 2.0（BSD-3-Clause）統合を最優先適用する。
