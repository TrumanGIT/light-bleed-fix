#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <winrt/base.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace RE {
    class NiLight;
}

namespace Manager {
    struct Entry;
}

constexpr std::uint32_t kCubeFaces = 6;
constexpr std::uint32_t kCubeMaxLights = 16;
constexpr std::uint32_t kCubeDefaultLights = 12;
constexpr std::uint32_t kCubeMaxLayers = kCubeMaxLights * kCubeFaces;
// First shader resource slot used by the light bleed fix; must match the
// HLSL declarations (t32/t33).
constexpr std::uint32_t kLbfFirstSlot = 32;

class CubeDepthMap {
public:
    struct CollectedGeometry {
        std::vector<float> positions;
        std::vector<std::uint16_t> indices;
    };

    struct ShapeDebug {
        float nearestDistance{};
        std::uint32_t vertices{};
        bool degenerate{};
        bool misplaced{};
        bool nonfinite{};
    };

    struct CollectResult {
        bool success = false;
        std::vector<CollectedGeometry> shapes;
        std::uint32_t shapesCount = 0;
        std::uint32_t degenerate = 0;
        std::uint32_t misplaced = 0;
        std::uint32_t nonfinite = 0;
        std::vector<ShapeDebug> nearest;
        std::uint32_t skippedNotTri = 0;
        std::uint32_t skippedOutside = 0;
        std::uint32_t skippedNoRenderer = 0;
        std::uint32_t skippedSkinned = 0;
        std::uint32_t skippedAlpha = 0;
        std::uint32_t skippedTooManyIndices = 0;
        std::uint32_t skippedNoRawData = 0;
        std::uint32_t skippedSmall = 0;
        std::uint32_t halfPrec = 0;
        float builtRadius = 0.0f;
        std::int64_t ms = 0;
    };

    struct RenderOutcome {
        bool success = false;
        std::uint32_t slot = 0;
        std::uint32_t shapes = 0;
        std::uint32_t tris = 0;
        std::int64_t ms = 0;
    };

    struct OccluderLight {
        float posX, posY, posZ;
        float radius;
        std::uint32_t slot;
        std::uint32_t enabled;
        float pad[2];
    };
    static_assert(sizeof(OccluderLight) == 32);

    CollectResult Collect(RE::NiLight* a_light, const Manager::Entry& a_entry);
    RenderOutcome Render(RE::NiLight* a_light, const Manager::Entry& a_entry,
                         const std::vector<CollectedGeometry>& a_shapes, std::uint32_t a_slot);
    void ReadBackFaceCenters(std::uint32_t a_slot, RE::NiLight* a_light);
    void UpdatePreviews(bool a_uiOpen, RE::NiLight* a_selected, float a_contrast);
    void ReleasePreviews();
    void ReleaseSlot(RE::NiLight* a_light);
    std::uint32_t AcquireSlot(RE::NiLight* a_light, std::uint32_t a_generation);
    bool HasFreeSlot();
    void TickPendingPreviewRelease();
    ID3D11ShaderResourceView* GetPreviewSRV(std::uint32_t a_face) const;
    bool IsReady() const { return initialized; }
    std::uint32_t GetMaxLights() const { return maxLights; }
    std::uint32_t GetCubeSize() const { return cubeSize; }
    void Configure(std::uint32_t a_maxLights, std::uint32_t a_cubeSize);

    void SetOccluder(std::uint32_t a_slot, const RE::NiPoint3& a_worldPos, float a_radius);
    void ClearOccluder(std::uint32_t a_slot);
    void BindForLighting();
    void AdvanceFrame();
    void NotifySetupGeometry();
    void RefreshOccluders();
    void TickCounters(bool a_debugEnabled);

private:
    struct TempShape {
        winrt::com_ptr<ID3D11Buffer> vertexBuffer;
        winrt::com_ptr<ID3D11Buffer> indexBuffer;
        std::uint32_t indexCount = 0;
    };

    bool EnsureResources();
    bool EnsurePreviewTextures();
    bool CompileShader(const std::string& a_path, const char* a_entry, const char* a_profile, ID3D11Device* a_device,
                       ID3D11VertexShader** a_vertexShader, ID3D11PixelShader** a_pixelShader,
                       ID3DBlob** a_blob = nullptr);
    void CreateCubeResources();
    void CreateLayerSRVs(RE::NiLight* a_light, std::uint32_t a_slot, std::uint32_t a_generation);
    void MarkPreviewsDirty() { previewValid = false; }
    void UploadOccluders();

    bool RenderCube(std::uint32_t a_slot, const RE::NiPoint3& a_lightPosition, float a_radius,
                    const std::vector<TempShape>& a_shapes);
    bool EnsureReadbackTexture();
    bool RenderPreviews(std::uint32_t a_slot, float a_contrast);

    std::uint32_t maxLights = kCubeDefaultLights;
    std::uint32_t cubeSize = 256;
    bool initialized = false;

    winrt::com_ptr<ID3D11Texture2D> cubeTexture;
    std::array<winrt::com_ptr<ID3D11DepthStencilView>, kCubeMaxLayers> faceDSVs;
    winrt::com_ptr<ID3D11ShaderResourceView> cubeSRV;
    winrt::com_ptr<ID3D11DepthStencilState> depthState;
    winrt::com_ptr<ID3D11RasterizerState> rasterState;
    winrt::com_ptr<ID3D11Buffer> faceCB;
    winrt::com_ptr<ID3D11VertexShader> depthVS;
    winrt::com_ptr<ID3D11PixelShader> depthPS;
    winrt::com_ptr<ID3D11VertexShader> previewVS;
    winrt::com_ptr<ID3D11PixelShader> previewPS;
    winrt::com_ptr<ID3D11InputLayout> depthInputLayout;
    winrt::com_ptr<ID3D11SamplerState> previewSampler;
    winrt::com_ptr<ID3D11Buffer> previewCB;

    static constexpr std::uint32_t kMaxOccluders = kCubeMaxLights;
    OccluderLight occluders[kMaxOccluders]{};
    winrt::com_ptr<ID3D11Buffer> occluderBuffer;
    winrt::com_ptr<ID3D11ShaderResourceView> occluderSRV;

    std::array<std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kCubeFaces>, kCubeMaxLights> slotSRVs;
    std::array<RE::NiLight*, kCubeMaxLights> slotOwner{};

    std::array<winrt::com_ptr<ID3D11Texture2D>, kCubeFaces> previewTextures;
    std::array<winrt::com_ptr<ID3D11RenderTargetView>, kCubeFaces> previewRTVs;
    std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kCubeFaces> previewSRVs;
    winrt::com_ptr<ID3D11Texture2D> readbackTexture;
    std::array<winrt::com_ptr<ID3D11Texture2D>, kCubeFaces> pendingTextures{};
    std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kCubeFaces> pendingSRVs{};
    std::uint32_t pendingFrames = 0;

    RE::NiLight* previewLight = nullptr;
    float previewContrast = 0.0f;
    bool previewValid = false;

    void BindLightingResources();

    std::mutex slotMutex;

    // ponytail: render-thread-only; make atomic if a worker ever touches these.
    std::uint64_t frameId{0};
    std::uint64_t boundFrameId{0};
    std::uint64_t lastRefreshFrameId{~0ULL};
    bool bindDirty{true};
    std::uint64_t setupGeometryCalls{0};
    std::uint64_t actualBinds{0};
    std::uint64_t occluderRefreshes{0};
    std::chrono::steady_clock::time_point lastCounterLog{std::chrono::steady_clock::now()};
};