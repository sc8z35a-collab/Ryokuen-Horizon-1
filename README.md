# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 2 Engine & Vertical Slice

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 TBDR 一人称オープンワールド 3D ゲームプロジェクト。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 TBDR グラフィック・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 2 実装済みコア機能
- **TBDR 2-Subpass Deferred PBR + 4 段安定 CSM**：`R8G8B8A8` + `A2B10G10R10` + `B10G11R11` + `D32_SFLOAT`（Reverse-Z）をオンチップタイルメモリで処理し、前段の 4 段 CSM（Practical Split + Texel-Grid Snapping）から 8-tap 回転ポアソンソフトシャドウを評価。
- **3D Interior Mapping・Qualcomm SGSR 2.0・高度グラフィックシェーダー（全 19 本 SPIR-V 1.6）**：
  - フラグメント内 3D 室内レイキャスト（Interior Mapping）によるゼロ追加帯域の高層窓奥行き表現
  - Qualcomm 公式 SGSR 2.0（BSD-3-Clause、SHA 固定）Vulkan 1.3 移植版＋YCoCg Variance Clipping TAAU フォールバック
  - 1/2 解像度 GTAO、Reverse-Z Hi-Z、GGX Stochastic SSR、Sky-View 大気散乱 LUT、3D フロストゥムボリュメトリックフォグ、Dual-Kawase 物理ブルーム、256-bin ヒストグラム自動露出、GPU Compute スキニング、GPU カリング、AgX＋DoF＋CAS＋HDR10 ST.2084 PQ
- **熱予算駆動ナラティブ天候（Thermal-Adaptive Atmosphere）**：ADPF Thermal API（10.5 秒レート制限遵守＋ヒステリシス制御）の発熱状態を海霧・スコール接近演出へ連動させ、遠景カリングを自然に統合。
- **MIT `tinygltf` v3 + KTX2/ASTC 厳格ローダー**：SHA 固定 C11 メモリオンリー実装（`TG3_STRICT`、ファイルシステム I/O 無効）＋ASTC フォーマット・DoS サイズ上限検査。
- **4 輪 Pacejka 車両物理・空間ハッシュ群衆 AI・AAudio 3D 音響・Android 16 ハプティクス**：
  - 路面濡れ度 `rainWetness` 連動のタイヤ摩擦変化（乾路面 μ=1.06 → 豪雨 μ=0.58）と 6 速 AT コックピット計器
  - O(1) 空間ハッシュ回避・信号制御・雨天傘行動・3 段階距離 LOD（30Hz / 10Hz / 2Hz）群衆＆交通 AI
  - NDK `AAudio` 低遅延ロックフリー 3D 立体音響（ドップラー・雨音・エンジン倍音・高架下/ガレージリバーブ、`onPause` 即時停止で Android 17 Background audio hardening 準拠）＋Android 16 `BasicEnvelopeBuilder` ハプティクス
- **セキュリティ＆ビルド品質ゲート**：`INTERNET`・危険権限ゼロ（通常権限はハプティクス用 `VIBRATE` のみ）、単一エイリアス StrongBox/TEE AES-256-GCM 原子 2 世代セーブ、起動時 SHA-256 SPIR-V 自己整合性検証（フェイルクローズ）、Debug + `llvm-strip` 済み Release APK＋シンボル分離保管、16KB ELF/GNU_RELRO/ZipAlign 検証。

## ビルド＆全 5 品質ゲート検証
```bash
./scripts/verify_all.sh
```