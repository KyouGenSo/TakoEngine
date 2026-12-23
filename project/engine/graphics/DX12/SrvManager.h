#pragma once
#include <d3d12.h>
#include <wrl.h>
#include <memory>
#include "DescriptorHeap.h"

namespace Tako {

  class DX12Basic;

  /// <summary>
  /// SRV/UAV ディスクリプタ管理クラス
  /// フリーリスト方式によるインデックス管理
  /// </summary>
  class TAKO_API SrvManager {
  private: // シングルトン設定
    static std::unique_ptr<SrvManager> instance_;

    struct Token {};  ///< 外部からの直接生成を防ぐ生成キー
    ~SrvManager() = default;

    friend struct std::default_delete<SrvManager>;

  public:
    explicit SrvManager(Token) {}
    SrvManager(const SrvManager&) = delete;
    SrvManager& operator=(const SrvManager&) = delete;

  public: //定数
    static constexpr uint32_t kMaxSRVCount = 2048;  ///< 最大 SRV 数（テクスチャ数）
    static constexpr uint32_t kInvalidIndex = DescriptorHeap::kInvalidIndex;  ///< 無効番兵。Allocate 失敗時もこの値を返す

  public: //メンバー関数

    /// <summary>
    /// インスタンスの取得
    /// </summary>
    /// <returns>SrvManager のシングルトンインスタンス</returns>
    static SrvManager* GetInstance();

    /// <summary>
    /// 初期化
    /// </summary>
    /// <param name="dx12">DirectX 12基盤システムのポインタ</param>
    void Initialize(DX12Basic* dx12);

    /// <summary>
    /// 終了処理。ヒープのみ解放しインスタンスは温存する
    /// （以後の GetInstance() は有効なまま、Free() は no-op になる）
    /// </summary>
    void Finalize();

    /// <summary>
    /// 描画前の処理
    /// </summary>
    void BeginDraw();

    /// <summary>
    /// SRV の確保
    /// </summary>
    /// <returns>確保された SRV のインデックス。枯渇時は kInvalidIndex</returns>
    uint32_t Allocate();

    /// <summary>
    /// SRV の解放
    /// </summary>
    /// <param name="srvIndex">解放する SRV のインデックス</param>
    void Free(uint32_t srvIndex);

    /// <summary>
    /// SRV 生成(テクスチャ用)
    /// </summary>
    /// <param name="srvIndex">SRV を作成するインデックス</param>
    /// <param name="pResource">テクスチャリソース</param>
    /// <param name="format">テクスチャフォーマット</param>
    /// <param name="mipLevels">ミップマップレベル数</param>
    /// <param name="forceOpaqueAlpha">true でアルファを常に 1.0 としてサンプルさせる (RT を ImGui 等で不透明表示する用途)</param>
    void CreateSRVForTexture2D(uint32_t srvIndex, ID3D12Resource* pResource, DXGI_FORMAT format, UINT mipLevels, bool forceOpaqueAlpha = false);

    /// <summary>
    /// SRV 生成(StructuredBuffer 用)
    /// </summary>
    /// <param name="srvIndex">SRV を作成するインデックス</param>
    /// <param name="pResource">StructuredBuffer リソース</param>
    /// <param name="numElements">要素数</param>
    /// <param name="structureByteStride">1要素のバイトサイズ</param>
    void CreateSRVForStructuredBuffer(uint32_t srvIndex, ID3D12Resource* pResource, UINT numElements, UINT structureByteStride);

    /// <summary>
    /// UAV 生成(ComputeShader 用)
    /// </summary>
    /// <param name="srvIndex">UAV を作成するインデックス</param>
    /// <param name="pResource">UAV リソース</param>
    /// <param name="numElements">要素数</param>
    /// <param name="structureByteStride">1要素のバイトサイズ</param>
    void CreateUAV(uint32_t srvIndex, ID3D12Resource* pResource, UINT numElements, UINT structureByteStride);

    /// <summary>
    /// UAV 生成(ComputeShader で書くテクスチャ用。RWTexture2DArray で、全部の配列要素に書ける)
    /// </summary>
    /// <param name="srvIndex">UAV を作成するインデックス</param>
    /// <param name="pResource">テクスチャリソース</param>
    /// <param name="mipSlice">書き込むミップマップの段</param>
    void CreateUAVForTexture2DArray(uint32_t srvIndex, ID3D12Resource* pResource, UINT mipSlice);

    /// <summary>
    /// SRV 生成(CubeMap 用)
    /// </summary>
    /// <param name="srvIndex">SRV を作成するインデックス</param>
    /// <param name="pResource">CubeMap テクスチャリソース</param>
    /// <param name="format">テクスチャフォーマット</param>
    /// <param name="mipLevels">ミップマップレベル数</param>
    /// <param name="mostDetailedMip">シェーダーからの 0 段目にするミップマップの段</param>
    void CreateSRVForCubeMap(uint32_t srvIndex, ID3D12Resource* pResource, DXGI_FORMAT format, UINT mipLevels, UINT mostDetailedMip = 0);

    /// <summary>
    /// GraphicsRootDescriptorTable に SRV をセット
    /// </summary>
    /// <param name="rootParameterIndex">ルートパラメータのインデックス</param>
    /// <param name="srvIndex">設定する SRV のインデックス</param>
    void SetGraphicsRootDescriptorTable(UINT rootParameterIndex, uint32_t srvIndex);

    /// <summary>
    /// ComputeRootDescriptorTable に SRV をセット
    /// </summary>
    /// <param name="rootParameterIndex">ルートパラメータのインデックス</param>
    /// <param name="srvIndex">設定する SRV のインデックス</param>
    void SetComputeRootDescriptorTable(UINT rootParameterIndex, uint32_t srvIndex);

    //============================================================
    //Getter
    //============================================================
    /// <summary>
    /// 確保可能チェック
    /// </summary>
    /// <returns>確保可能な場合 true、不可能な場合 false</returns>
    bool CanAllocate() const;

    /// <summary>
    /// 使用中かどうかチェック
    /// </summary>
    /// <param name="srvIndex">チェックする SRV のインデックス</param>
    /// <returns>使用中の場合 true、未使用の場合 false</returns>
    bool IsAllocated(uint32_t srvIndex) const;

    uint32_t GetAllocatedCount() const { return heap_.GetAllocatedCount(); }

    /// <summary>
    /// 指定番号の CPU ディスクリプタハンドルを取得
    /// </summary>
    /// <param name="srvIndex">取得するディスクリプタのインデックス</param>
    /// <returns>CPU ディスクリプタハンドル</returns>
    D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandle(uint32_t srvIndex) const;

    /// <summary>
    /// 指定番号の GPU ディスクリプタハンドルを取得
    /// </summary>
    /// <param name="srvIndex">取得するディスクリプタのインデックス</param>
    /// <returns>GPU ディスクリプタハンドル</returns>
    D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandle(uint32_t srvIndex) const;

    ID3D12DescriptorHeap* GetDescriptorHeap() const { return heap_.GetHeap(); }

  private: //メンバー変数

    DX12Basic* dx12_ = nullptr;  ///< DirectX 12基盤システムへのポインタ

    DescriptorHeap heap_;  ///< SRV/UAV 用ディスクリプタヒープ＋インデックスアロケータ

  };

} // namespace Tako
