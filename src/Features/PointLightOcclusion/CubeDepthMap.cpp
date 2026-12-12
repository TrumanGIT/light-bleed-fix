#include "Features/PointLightOcclusion/CubeDepthMap.h"

#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <directxtk/SimpleMath.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Manager.h"
#include "Overlay.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSTriShape.h"
#include "RE/B/BSVisit.h"
#include "RE/N/NiBound.h"
#include "RE/N/NiLight.h"
#include "RE/N/NiPoint3.h"
#include "RE/R/Renderer.h"
#include "RE/T/TES.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/V/VertexDesc.h"

namespace {

    constexpr const char* kShaderPath = "Data\\Shaders\\LightBleedFix\\CubeDepthMap.hlsl";
    constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;

    struct FaceConstants {
        DirectX::SimpleMath::Matrix ViewProj;
        float Radius;
        float Contrast;
        float Pad[2];
    };
    static_assert(sizeof(FaceConstants) == 80, "FaceConstants must be 80 bytes");

    struct Face {
        const char* Name;
        DirectX::SimpleMath::Vector3 Forward;
        DirectX::SimpleMath::Vector3 Right;
        DirectX::SimpleMath::Vector3 Up;
    };

    const Face kFaces[6] = {
        {"+X", {1, 0, 0}, {0, 0, -1}, {0, 1, 0}}, {"-X", {-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
        {"+Y", {0, 1, 0}, {1, 0, 0}, {0, 0, -1}}, {"-Y", {0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
        {"+Z", {0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  {"-Z", {0, 0, -1}, {-1, 0, 0}, {0, 1, 0}},
    };

    DirectX::SimpleMath::Matrix BuildFaceViewProj(int a_face, float a_radius) {
        const Face& face = kFaces[a_face];

        DirectX::SimpleMath::Matrix view = DirectX::SimpleMath::Matrix::Identity;
        view._11 = face.Right.x;
        view._12 = face.Right.y;
        view._13 = face.Right.z;
        view._21 = face.Up.x;
        view._22 = face.Up.y;
        view._23 = face.Up.z;
        view._31 = face.Forward.x;
        view._32 = face.Forward.y;
        view._33 = face.Forward.z;

        const float nearPlane = 1.0f;
        const float farPlane = a_radius * 10.0f + 10.0f;
        const float range = farPlane - nearPlane;
        const float scale = 1.0f / std::tan(0.7853981634f);

        DirectX::SimpleMath::Matrix projection = DirectX::SimpleMath::Matrix::Identity;
        projection._11 = scale;
        projection._22 = scale;
        projection._33 = farPlane / range;
        projection._34 = -(farPlane * nearPlane) / range;
        projection._43 = 1.0f;
        projection._44 = 0.0f;

        return projection * view;
    }

    constexpr UINT kScopedCBSlots = 2;

    bool BoxOverlapsExpandedBound(float minX, float minY, float minZ, float maxX, float maxY, float maxZ,
                                  const RE::NiBound& a_bound) {
        const float radius = a_bound.radius * 2.0f;
        const float dx = std::max({a_bound.center.x - maxX, 0.0f, minX - a_bound.center.x});
        const float dy = std::max({a_bound.center.y - maxY, 0.0f, minY - a_bound.center.y});
        const float dz = std::max({a_bound.center.z - maxZ, 0.0f, minZ - a_bound.center.z});
        return dx * dx + dy * dy + dz * dz <= radius * radius;
    }

    ID3D11Device* GetD3DDevice() {
        auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
        return renderer != nullptr ? reinterpret_cast<ID3D11Device*>(renderer->GetRuntimeData().forwarder) : nullptr;
    }

    ID3D11DeviceContext* GetD3DContext() {
        auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
        return renderer != nullptr ? reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context)
                                           : nullptr;
    }

    class ScopedState {
    public:
        explicit ScopedState(ID3D11DeviceContext* a_context) : context(a_context) {
            context->OMGetRenderTargets(8, rtvs.data(), &dsv);
            context->OMGetDepthStencilState(&depthStencilState, &stencilRef);
            context->RSGetState(&rasterState);
            UINT viewportCount = 16;
            context->RSGetViewports(&viewportCount, viewports);
            savedViewportCount = viewportCount;
            context->IAGetInputLayout(&inputLayout);
            context->VSGetShader(&vertexShader, nullptr, 0);
            context->PSGetShader(&pixelShader, nullptr, 0);
            context->VSGetConstantBuffers(0, kScopedCBSlots, vsConstantBuffers);
            context->PSGetConstantBuffers(0, kScopedCBSlots, psConstantBuffers);
            context->PSGetShaderResources(0, 2, psShaderResources);
            context->PSGetSamplers(0, 2, psSamplers);

            context->OMGetBlendState(&blendState, blendFactor, &sampleMask);
            context->GSGetShader(&geometryShader, nullptr, 0);
            context->HSGetShader(&hullShader, nullptr, 0);
            context->DSGetShader(&domainShader, nullptr, 0);

            context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            context->GSSetShader(nullptr, nullptr, 0);
            context->HSSetShader(nullptr, nullptr, 0);
            context->DSSetShader(nullptr, nullptr, 0);

            context->IAGetVertexBuffers(0, 1, &vertexBuffer, &vertexStride, &vertexOffset);
            context->IAGetIndexBuffer(&indexBuffer, &indexFormat, &indexOffset);
            context->IAGetPrimitiveTopology(&topology);
        }

        ~ScopedState() {
            context->OMSetRenderTargets(8, rtvs.data(), dsv);
            context->OMSetBlendState(blendState, blendFactor, sampleMask);
            context->GSSetShader(geometryShader, nullptr, 0);
            context->HSSetShader(hullShader, nullptr, 0);
            context->DSSetShader(domainShader, nullptr, 0);
            context->VSSetConstantBuffers(0, kScopedCBSlots, vsConstantBuffers);
            context->PSSetConstantBuffers(0, kScopedCBSlots, psConstantBuffers);
            context->PSSetShaderResources(0, 2, psShaderResources);
            context->PSSetSamplers(0, 2, psSamplers);
            context->VSSetShader(vertexShader, nullptr, 0);
            context->PSSetShader(pixelShader, nullptr, 0);
            context->IASetInputLayout(inputLayout);
            context->IASetVertexBuffers(0, 1, &vertexBuffer, &vertexStride, &vertexOffset);
            context->IASetIndexBuffer(indexBuffer, indexFormat, indexOffset);
            context->IASetPrimitiveTopology(topology);
            context->RSSetViewports(savedViewportCount, viewports);
            context->RSSetState(rasterState);
            context->OMSetDepthStencilState(depthStencilState, stencilRef);
            Release();
        }

    private:
        void Release() {
            if (blendState) blendState->Release();
            if (geometryShader) geometryShader->Release();
            if (hullShader) hullShader->Release();
            if (domainShader) domainShader->Release();
            for (ID3D11RenderTargetView* renderTarget : rtvs) {
                if (renderTarget) renderTarget->Release();
            }
            if (dsv) dsv->Release();
            if (depthStencilState) depthStencilState->Release();
            if (rasterState) rasterState->Release();
            if (inputLayout) inputLayout->Release();
            if (vertexShader) vertexShader->Release();
            if (pixelShader) pixelShader->Release();
            for (ID3D11Buffer* buffer : vsConstantBuffers) {
                if (buffer) buffer->Release();
            }
            for (ID3D11Buffer* buffer : psConstantBuffers) {
                if (buffer) buffer->Release();
            }
            for (ID3D11ShaderResourceView* view : psShaderResources) {
                if (view) view->Release();
            }
            for (ID3D11SamplerState* sampler : psSamplers) {
                if (sampler) sampler->Release();
            }
            if (vertexBuffer) vertexBuffer->Release();
            if (indexBuffer) indexBuffer->Release();
        }

        ID3D11DeviceContext* context = nullptr;
        std::array<ID3D11RenderTargetView*, 8> rtvs{};
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11DepthStencilState* depthStencilState = nullptr;
        UINT stencilRef = 0;
        ID3D11RasterizerState* rasterState = nullptr;
        D3D11_VIEWPORT viewports[16]{};
        UINT savedViewportCount = 0;
        ID3D11InputLayout* inputLayout = nullptr;
        ID3D11VertexShader* vertexShader = nullptr;
        ID3D11PixelShader* pixelShader = nullptr;
        ID3D11Buffer* vsConstantBuffers[kScopedCBSlots]{};
        ID3D11Buffer* psConstantBuffers[kScopedCBSlots]{};
        ID3D11ShaderResourceView* psShaderResources[2]{};
        ID3D11SamplerState* psSamplers[2]{};
        ID3D11BlendState* blendState = nullptr;
        float blendFactor[4]{};
        UINT sampleMask = 0;
        ID3D11GeometryShader* geometryShader = nullptr;
        ID3D11HullShader* hullShader = nullptr;
        ID3D11DomainShader* domainShader = nullptr;
        ID3D11Buffer* vertexBuffer = nullptr;
        UINT vertexStride = 0;
        UINT vertexOffset = 0;
        ID3D11Buffer* indexBuffer = nullptr;
        DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
        UINT indexOffset = 0;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    };

}  // namespace

namespace {

    struct FailureLogState {
        std::uint64_t light = 0;
        std::uint32_t generation = 0;
        std::int64_t lastLog = 0;
        std::uint32_t failures = 0;
    };

    std::mutex& FailureLogMutex() {
        static std::mutex mutex;
        return mutex;
    }

    std::unordered_map<std::uint64_t, FailureLogState>& FailureLogs() {
        static std::unordered_map<std::uint64_t, FailureLogState> logs;
        return logs;
    }

    // Logs at most once per backoff step (1/2/4/8/16/30 s) per light and generation.
    template <typename a_logFn>
    void LogThrottled(RE::NiLight* a_light, std::uint32_t a_generation, a_logFn&& a_log) {
        static constexpr std::int64_t kBackoffMs[] = {1000, 2000, 4000, 8000, 16000, 30000};
        const auto key = reinterpret_cast<std::uintptr_t>(a_light);
        const auto now =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        std::lock_guard<std::mutex> lock(FailureLogMutex());
        auto& state = FailureLogs()[key];
        if (state.light != key || state.generation != a_generation) {
            state.light = key;
            state.generation = a_generation;
            state.failures = 0;
            state.lastLog = 0;
        }
        if (state.failures == 0) {
            a_log();
            state.failures = 1;
            state.lastLog = now;
            return;
        }
        const auto index = std::min<std::size_t>(state.failures - 1, std::size(kBackoffMs) - 1);
        if (now - state.lastLog >= kBackoffMs[index]) {
            a_log();
            state.failures++;
            state.lastLog = now;
        }
    }

    void ForgetFailure(RE::NiLight* a_light, std::uint32_t a_generation) {
        std::lock_guard<std::mutex> lock(FailureLogMutex());
        const auto key = reinterpret_cast<std::uintptr_t>(a_light);
        auto& logs = FailureLogs();
        const auto it = logs.find(key);
        if (it != logs.end() && it->second.generation == a_generation) {
            logs.erase(it);
        }
    }

    void ForgetFailures(RE::NiLight* a_light) {
        std::lock_guard<std::mutex> lock(FailureLogMutex());
        FailureLogs().erase(reinterpret_cast<std::uintptr_t>(a_light));
    }

}  // namespace

CubeDepthMap::CollectResult CubeDepthMap::Collect(RE::NiLight* a_light, const Manager::Entry& a_entry) {
    CollectResult result{};
    if (a_light == nullptr) {
        return result;
    }

    const auto start = std::chrono::steady_clock::now();

    float radius = 0.0f;
    if (auto* overlay = LBF::GetOverlay(a_light)) {
        radius = overlay->radius;
    }
    if (radius <= 0.0f) {
        radius = a_entry.radius;
    }
    result.builtRadius = radius;
    const float collectRadius = radius * 1.15f;

    const RE::NiPoint3 lightPosition = a_light->world.translate;

    std::vector<RE::NiPointer<RE::BSTriShape>> collected;
    std::uint32_t skippedNotTri = 0;
    std::uint32_t skippedOutside = 0;
    std::uint32_t skippedNoRenderer = 0;
    std::uint32_t skippedSkinned = 0;
    std::uint32_t skippedAlpha = 0;
    std::uint32_t skippedTooMany = 0;
    std::uint32_t skippedNoRawData = 0;
    std::uint32_t skippedSmall = 0;
    std::uint32_t loggedSmall = 0;
    std::uint32_t halfPrec = 0;
    std::uint32_t loggedDecode = 0;

    auto* tes = RE::TES::GetSingleton();
    if (tes == nullptr) {
        logger::error("[LBF] cube: TES unavailable during collect ptr={:x}", reinterpret_cast<std::uintptr_t>(a_light));
        return result;
    }

    const auto touches = [&lightPosition, collectRadius](const RE::NiBound& a_bound) {
        return lightPosition.GetDistance(a_bound.center) <= collectRadius + a_bound.radius;
    };

    const float minOccluder = Manager::g_minOccluderRadius.load();
    tes->ForEachReference([&](RE::TESObjectREFR* a_ref) -> RE::BSContainer::ForEachResult {
        if (a_ref == nullptr || a_ref->IsDisabled()) {
            return RE::BSContainer::ForEachResult::kContinue;
        }

        auto* base = a_ref->GetBaseObject();
        if (base == nullptr || !base->Is(RE::FormType::Static)) {
            return RE::BSContainer::ForEachResult::kContinue;
        }

        auto* root = a_ref->Get3D();
        if (root == nullptr) {
            ++skippedOutside;
            return RE::BSContainer::ForEachResult::kContinue;
        }
        if (minOccluder > 0.0f && root->worldBound.radius < minOccluder) {
            ++skippedSmall;
            if (Manager::g_debugCounters.load() && loggedSmall < 20) {
                logger::info("skipped small ref={:08X} radius={:.1f}", static_cast<std::uint32_t>(a_ref->GetFormID()),
                             root->worldBound.radius);
                ++loggedSmall;
            }
            return RE::BSContainer::ForEachResult::kContinue;
        }
        if (!touches(root->worldBound)) {
            ++skippedOutside;
            return RE::BSContainer::ForEachResult::kContinue;
        }

        RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) -> RE::BSVisit::BSVisitControl {
            if (a_geometry == nullptr) {
                return RE::BSVisit::BSVisitControl::kContinue;
            }

            auto* tri = a_geometry->AsTriShape();
            if (tri == nullptr) {
                ++skippedNotTri;
                return RE::BSVisit::BSVisitControl::kContinue;
            }
            if (!touches(a_geometry->worldBound)) {
                ++skippedOutside;
                return RE::BSVisit::BSVisitControl::kContinue;
            }

            auto& runtime = a_geometry->GetGeometryRuntimeData();
            auto* rendererData = runtime.rendererData;
            if (rendererData == nullptr) {
                ++skippedNoRenderer;
                return RE::BSVisit::BSVisitControl::kContinue;
            }
            if (runtime.skinInstance.get() != nullptr) {
                ++skippedSkinned;
                return RE::BSVisit::BSVisitControl::kContinue;
            }
            const bool hasAlpha = runtime.alphaProperty.get() != nullptr;
            if (hasAlpha) {
                ++skippedAlpha;
                return RE::BSVisit::BSVisitControl::kContinue;
            }

            const auto triData = tri->GetTrishapeRuntimeData();
            if (triData.triangleCount * 3 > 0xFFFF || triData.vertexCount > 0xFFFF) {
                ++skippedTooMany;
                return RE::BSVisit::BSVisitControl::kContinue;
            }

            collected.emplace_back(tri);
            return RE::BSVisit::BSVisitControl::kContinue;
        });

        return RE::BSContainer::ForEachResult::kContinue;
    });

    result.shapes.reserve(collected.size());
    for (const auto& shapePointer : collected) {
        RE::BSTriShape* tri = shapePointer.get();
        if (tri == nullptr) {
            ++skippedNoRawData;
            continue;
        }

        auto& runtime = tri->GetGeometryRuntimeData();
        auto* rendererData = runtime.rendererData;
        if (rendererData == nullptr) {
            ++skippedNoRawData;
            continue;
        }

        auto& vertexDesc = rendererData->vertexDesc;
        if ((vertexDesc.GetFlags() & RE::BSGraphics::Vertex::VF_VERTEX) == 0) {
            ++skippedNoRawData;
            continue;
        }

        const std::uint64_t rawDesc = *reinterpret_cast<const std::uint64_t*>(&vertexDesc);
        const std::uint32_t stride = static_cast<std::uint32_t>(rawDesc & 0xF) * 4u;
        const std::uint32_t positionOffset = vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
        std::uint32_t positionSize = stride;
        const std::pair<RE::BSGraphics::Vertex::Flags, RE::BSGraphics::Vertex::Attribute> following[] = {
            {RE::BSGraphics::Vertex::VF_UV, RE::BSGraphics::Vertex::VA_TEXCOORD0},
            {RE::BSGraphics::Vertex::VF_UV_2, RE::BSGraphics::Vertex::VA_TEXCOORD1},
            {RE::BSGraphics::Vertex::VF_NORMAL, RE::BSGraphics::Vertex::VA_NORMAL},
            {RE::BSGraphics::Vertex::VF_TANGENT, RE::BSGraphics::Vertex::VA_BINORMAL},
            {RE::BSGraphics::Vertex::VF_COLORS, RE::BSGraphics::Vertex::VA_COLOR},
            {RE::BSGraphics::Vertex::VF_SKINNED, RE::BSGraphics::Vertex::VA_SKINNING},
            {RE::BSGraphics::Vertex::VF_EYEDATA, RE::BSGraphics::Vertex::VA_EYEDATA},
        };
        for (const auto& [flag, attribute] : following) {
            if ((vertexDesc.GetFlags() & flag) != 0) {
                const std::uint32_t offset = vertexDesc.GetAttributeOffset(attribute);
                if (offset > positionOffset) {
                    positionSize = std::min(positionSize, offset - positionOffset);
                }
            }
        }
        const bool flagFullPrec = (vertexDesc.GetFlags() & RE::BSGraphics::Vertex::VF_FULLPREC) != 0;
        const bool fullPrec = flagFullPrec || positionSize >= 12;
        if (stride < (fullPrec ? 12u : 6u) || positionSize < 6) {
            ++skippedNoRawData;
            continue;
        }
        const auto triData = tri->GetTrishapeRuntimeData();
        if (rendererData->rawVertexData == nullptr || rendererData->rawIndexData == nullptr) {
            ++skippedNoRawData;
            continue;
        }
        if (triData.vertexCount == 0 || triData.triangleCount == 0) {
            ++skippedNoRawData;
            continue;
        }

        if (!fullPrec) {
            ++halfPrec;
        }

        const std::uint8_t* positionBase = rendererData->rawVertexData + positionOffset;
        std::vector<float> positions;
        positions.reserve(triData.vertexCount * 3);

        float minX = std::numeric_limits<float>::infinity();
        float minY = minX;
        float minZ = minX;
        float maxX = -minX;
        float maxY = maxX;
        float maxZ = maxX;
        float minDistance = std::numeric_limits<float>::infinity();
        bool nonfiniteShape = false;
        std::uint32_t nonfiniteVerts = 0;
        RE::NiPoint3 dec0{};

        for (std::uint32_t vertex = 0; vertex < triData.vertexCount; ++vertex) {
            const std::uint8_t* vertexData = positionBase + vertex * stride;
            RE::NiPoint3 local;
            if (fullPrec) {
                const float* position = reinterpret_cast<const float*>(vertexData);
                local = RE::NiPoint3(position[0], position[1], position[2]);
            } else {
                const auto* h = reinterpret_cast<const DirectX::PackedVector::HALF*>(vertexData);
                local = RE::NiPoint3(DirectX::PackedVector::XMConvertHalfToFloat(h[0]),
                                     DirectX::PackedVector::XMConvertHalfToFloat(h[1]),
                                     DirectX::PackedVector::XMConvertHalfToFloat(h[2]));
            }
            if (vertex == 0) {
                dec0 = local;
            }
            RE::NiPoint3 world = tri->world * local;
            if (!std::isfinite(world.x) || !std::isfinite(world.y) || !std::isfinite(world.z)) {
                nonfiniteShape = true;
                ++nonfiniteVerts;
                world = lightPosition;
            } else {
                minX = std::min(minX, world.x);
                minY = std::min(minY, world.y);
                minZ = std::min(minZ, world.z);
                maxX = std::max(maxX, world.x);
                maxY = std::max(maxY, world.y);
                maxZ = std::max(maxZ, world.z);

                const float dx = world.x - lightPosition.x;
                const float dy = world.y - lightPosition.y;
                const float dz = world.z - lightPosition.z;
                minDistance = std::min(minDistance, std::sqrt(dx * dx + dy * dy + dz * dz));
            }
            const RE::NiPoint3 relative = world - lightPosition;
            positions.push_back(relative.x);
            positions.push_back(relative.y);
            positions.push_back(relative.z);
        }

        const bool degenerate = !nonfiniteShape && (maxX - minX < 1.0f) && (maxY - minY < 1.0f) && (maxZ - minZ < 1.0f);
        const bool misplaced =
            !nonfiniteShape && !BoxOverlapsExpandedBound(minX, minY, minZ, maxX, maxY, maxZ, tri->worldBound);
        if (nonfiniteShape) {
            ++result.nonfinite;
        }
        if (degenerate) {
            ++result.degenerate;
        }
        if (misplaced) {
            ++result.misplaced;
        }
        if (!nonfiniteShape) {
            const CubeDepthMap::ShapeDebug debug{minDistance, triData.vertexCount, degenerate, misplaced, false};
            if (result.nearest.size() < 10) {
                result.nearest.push_back(debug);
            } else {
                const auto worst =
                    std::max_element(result.nearest.begin(), result.nearest.end(),
                                     [](const CubeDepthMap::ShapeDebug& a, const CubeDepthMap::ShapeDebug& b) {
                                         return a.nearestDistance < b.nearestDistance;
                                     });
                if (debug.nearestDistance < worst->nearestDistance) {
                    *worst = debug;
                }
            }
        }

        if (Manager::g_debugCounters.load() && loggedDecode < 5) {
            logger::info("decode desc={:#018x} stride={} getSize={} fullPrec={} positionSize={} flagFullPrec={} verts={} tris={} nonfiniteVerts={} dec0=({:.2f},{:.2f},{:.2f})",
                         rawDesc, stride, vertexDesc.GetSize(), fullPrec, positionSize, flagFullPrec,
                         triData.vertexCount, triData.triangleCount, nonfiniteVerts, dec0.x, dec0.y, dec0.z);
            ++loggedDecode;
        }
        const std::uint32_t indexCount = triData.triangleCount * 3;
        const auto* indices = static_cast<const std::uint16_t*>(rendererData->rawIndexData);
        std::vector<std::uint16_t> indexCopy(indices, indices + indexCount);
        result.shapes.push_back(CollectedGeometry{std::move(positions), std::move(indexCopy)});
    }

    result.skippedNotTri = skippedNotTri;
    result.skippedOutside = skippedOutside;
    result.skippedNoRenderer = skippedNoRenderer;
    result.skippedSkinned = skippedSkinned;
    result.skippedAlpha = skippedAlpha;
    result.skippedTooManyIndices = skippedTooMany;
    result.skippedNoRawData = skippedNoRawData;
    result.skippedSmall = skippedSmall;
    result.halfPrec = halfPrec;
    result.shapesCount = static_cast<std::uint32_t>(result.shapes.size());
    result.success = true;
    result.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    return result;
}

CubeDepthMap::RenderOutcome CubeDepthMap::Render(RE::NiLight* a_light, const Manager::Entry& a_entry,
                                                 const std::vector<CollectedGeometry>& a_shapes, std::uint32_t a_slot) {
    RenderOutcome outcome{};
    if (a_light == nullptr || a_slot == kNoSlot) {
        return outcome;
    }

    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) {
        logger::error("[LBF] cube: renderer unavailable during render ptr={:x}",
                      reinterpret_cast<std::uintptr_t>(a_light));
        return outcome;
    }
    ID3D11Device* device = GetD3DDevice();
    ID3D11DeviceContext* context = GetD3DContext();
    if (device == nullptr || context == nullptr) {
        logger::error("[LBF] cube: device/context unavailable during render ptr={:x}",
                      reinterpret_cast<std::uintptr_t>(a_light));
        return outcome;
    }
    if (!EnsureResources()) {
        logger::error("[LBF] cube: resources not ready during render");
        return outcome;
    }

    if (slotSRVs[a_slot][0].get() == nullptr) {
        CreateLayerSRVs(a_light, a_slot, a_entry.generation);
    }

    const auto start = std::chrono::steady_clock::now();

    float radius = 0.0f;
    if (auto* overlay = LBF::GetOverlay(a_light)) {
        radius = overlay->radius;
    }
    if (radius <= 0.0f) {
        radius = a_entry.radius;
    }

    std::vector<TempShape> temp;
    temp.reserve(a_shapes.size());

    for (const auto& geometry : a_shapes) {
        if (geometry.positions.size() % 3 != 0 || geometry.indices.empty()) {
            continue;
        }
        const std::uint32_t indexCount = static_cast<std::uint32_t>(geometry.indices.size());

        TempShape shape;
        D3D11_BUFFER_DESC vertexBufferDesc{};
        vertexBufferDesc.Usage = D3D11_USAGE_DEFAULT;
        vertexBufferDesc.ByteWidth = static_cast<UINT>(geometry.positions.size() * sizeof(float));
        vertexBufferDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA vertexData{};
        vertexData.pSysMem = geometry.positions.data();
        vertexData.SysMemPitch = vertexBufferDesc.ByteWidth;
        if (FAILED(device->CreateBuffer(&vertexBufferDesc, &vertexData, shape.vertexBuffer.put()))) {
            LogThrottled(a_light, a_entry.generation, [&] {
                logger::error("[LBF] cube: vertex buffer creation failed ptr={:x}",
                              reinterpret_cast<std::uintptr_t>(a_light));
            });
            Manager::g_failed.store(true);
            ReleaseSlot(a_light);
            return outcome;
        }

        D3D11_BUFFER_DESC indexBufferDesc{};
        indexBufferDesc.Usage = D3D11_USAGE_DEFAULT;
        indexBufferDesc.ByteWidth = static_cast<UINT>(indexCount * sizeof(std::uint16_t));
        indexBufferDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA indexData{};
        indexData.pSysMem = const_cast<std::uint16_t*>(geometry.indices.data());
        indexData.SysMemPitch = indexBufferDesc.ByteWidth;
        if (FAILED(device->CreateBuffer(&indexBufferDesc, &indexData, shape.indexBuffer.put()))) {
            LogThrottled(a_light, a_entry.generation, [&] {
                logger::error("[LBF] cube: index buffer creation failed ptr={:x}",
                              reinterpret_cast<std::uintptr_t>(a_light));
            });
            Manager::g_failed.store(true);
            shape.vertexBuffer = nullptr;
            ReleaseSlot(a_light);
            return outcome;
        }

        shape.indexCount = indexCount;
        temp.push_back(std::move(shape));
    }

    outcome.tris = 0;
    for (const auto& shape : temp) {
        outcome.tris += shape.indexCount / 3;
    }
    outcome.shapes = static_cast<std::uint32_t>(temp.size());
    outcome.slot = a_slot;

    if (!RenderCube(a_slot, a_light->world.translate, radius, temp)) {
        LogThrottled(a_light, a_entry.generation, [&] {
            logger::error("[LBF] cube: render failed ptr={:x}", reinterpret_cast<std::uintptr_t>(a_light));
        });
        Manager::g_failed.store(true);
        ReleaseSlot(a_light);
        return outcome;
    }

    ReadBackFaceCenters(a_slot, a_light);

    outcome.ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    outcome.success = true;
    ForgetFailure(a_light, a_entry.generation);
    MarkPreviewsDirty();
    return outcome;
}

bool CubeDepthMap::EnsureResources() {
    if (initialized) {
        return true;
    }

    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) {
        logger::error("[LBF] cube: renderer singleton unavailable");
        return false;
    }
    ID3D11Device* device = GetD3DDevice();
    if (device == nullptr) {
        logger::error("[LBF] cube: device unavailable");
        return false;
    }

    ID3DBlob* depthVSBlob = nullptr;
    if (!CompileShader(kShaderPath, "VSMain", "vs_5_0", device, depthVS.put(), nullptr, &depthVSBlob)) {
        return false;
    }
    if (!CompileShader(kShaderPath, "DepthPSMain", "ps_5_0", device, nullptr, depthPS.put(), nullptr)) {
        depthVSBlob->Release();
        return false;
    }
    if (!CompileShader(kShaderPath, "PreviewVS", "vs_5_0", device, previewVS.put(), nullptr, nullptr)) {
        depthVSBlob->Release();
        return false;
    }
    if (!CompileShader(kShaderPath, "PreviewPSMain", "ps_5_0", device, nullptr, previewPS.put(), nullptr)) {
        depthVSBlob->Release();
        return false;
    }

    D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    if (FAILED(device->CreateInputLayout(elements, 1, depthVSBlob->GetBufferPointer(), depthVSBlob->GetBufferSize(),
                                         depthInputLayout.put()))) {
        logger::error("[LBF] cube: could not create input layout");
        depthVSBlob->Release();
        return false;
    }
    depthVSBlob->Release();

    CreateCubeResources();
    if (cubeTexture.get() == nullptr || cubeSRV.get() == nullptr || depthState.get() == nullptr ||
        rasterState.get() == nullptr || faceCB.get() == nullptr || previewCB.get() == nullptr ||
        previewSampler.get() == nullptr) {
        logger::error("[LBF] cube: resource creation failed");
        return false;
    }

    initialized = true;
    logger::info("[LBF] cube resources ready size={} maxLights={} layers={}", cubeSize, maxLights,
                 maxLights * kCubeFaces);
    return true;
}

bool CubeDepthMap::CompileShader(const std::string& a_path, const char* a_entry, const char* a_profile,
                                 ID3D11Device* a_device, ID3D11VertexShader** a_vertexShader,
                                 ID3D11PixelShader** a_pixelShader, ID3DBlob** a_blob) {
    std::ifstream in(a_path, std::ios::binary);
    if (!in) {
        logger::error("[LBF] cube: shader not found: {}", a_path);
        return false;
    }
    std::string source{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    in.close();

    if (source.size() >= 3 && source.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        source.erase(0, 3);
    } else if (source.size() >= 2 && (source.compare(0, 2, "\xFF\xFE") == 0 || source.compare(0, 2, "\xFE\xFF") == 0)) {
        logger::error("[LBF] cube: shader is UTF-16, expected UTF-8: {}", a_path);
        return false;
    }

    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr =
        D3DCompile(source.c_str(), source.size(), "CubeDepthMap.hlsl", nullptr, nullptr, a_entry, a_profile,
                   D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        logger::error("[LBF] cube: shader compile failed {} ({}): {}", a_entry, a_profile,
                      errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown");
        if (errors) errors->Release();
        if (code) code->Release();
        return false;
    }
    if (errors) errors->Release();

    const HRESULT createHr =
        a_vertexShader != nullptr
            ? a_device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, a_vertexShader)
            : a_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, a_pixelShader);
    if (FAILED(createHr)) {
        logger::error("[LBF] cube: could not create shader {} ({})", a_entry, a_profile);
        code->Release();
        return false;
    }

    if (a_blob != nullptr) {
        *a_blob = code;
    } else {
        code->Release();
    }
    return true;
}

void CubeDepthMap::CreateCubeResources() {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) return;
    ID3D11Device* device = GetD3DDevice();
    if (device == nullptr) return;

    D3D11_TEXTURE2D_DESC textureDesc{};
    textureDesc.Width = cubeSize;
    textureDesc.Height = cubeSize;
    textureDesc.MipLevels = 1;
    textureDesc.ArraySize = maxLights * kCubeFaces;
    textureDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    textureDesc.SampleDesc.Count = 1;
    textureDesc.Usage = D3D11_USAGE_DEFAULT;
    textureDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    textureDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
    if (FAILED(device->CreateTexture2D(&textureDesc, nullptr, cubeTexture.put()))) {
        logger::error("[LBF] cube: could not create cube texture");
        return;
    }

    for (std::uint32_t slot = 0; slot < maxLights; ++slot) {
        for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
            D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
            viewDesc.Format = DXGI_FORMAT_D32_FLOAT;
            viewDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            viewDesc.Texture2DArray.MipSlice = 0;
            viewDesc.Texture2DArray.FirstArraySlice = slot * kCubeFaces + face;
            viewDesc.Texture2DArray.ArraySize = 1;
            if (FAILED(device->CreateDepthStencilView(cubeTexture.get(), &viewDesc,
                                                      faceDSVs[slot * kCubeFaces + face].put()))) {
                logger::error("[LBF] cube: could not create face depth view {} {}", slot, face);
                return;
            }
        }
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC cubeSRVDesc{};
    cubeSRVDesc.Format = DXGI_FORMAT_R32_FLOAT;
    cubeSRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
    cubeSRVDesc.TextureCubeArray.MostDetailedMip = 0;
    cubeSRVDesc.TextureCubeArray.MipLevels = 1;
    cubeSRVDesc.TextureCubeArray.First2DArrayFace = 0;
    cubeSRVDesc.TextureCubeArray.NumCubes = maxLights;
    if (FAILED(device->CreateShaderResourceView(cubeTexture.get(), &cubeSRVDesc, cubeSRV.put()))) {
        logger::error("[LBF] cube: could not create cube SRV");
        return;
    }

    D3D11_DEPTH_STENCIL_DESC depthDesc{};
    depthDesc.DepthEnable = TRUE;
    depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depthDesc.DepthFunc = D3D11_COMPARISON_LESS;
    depthDesc.StencilEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&depthDesc, depthState.put()))) {
        logger::error("[LBF] cube: could not create depth state");
        return;
    }

    D3D11_RASTERIZER_DESC rasterDesc{};
    rasterDesc.FillMode = D3D11_FILL_SOLID;
    rasterDesc.CullMode = D3D11_CULL_NONE;
    rasterDesc.FrontCounterClockwise = FALSE;
    rasterDesc.DepthBias = 0;
    rasterDesc.SlopeScaledDepthBias = 0.0f;
    rasterDesc.DepthBiasClamp = 0.0f;
    rasterDesc.DepthClipEnable = TRUE;
    rasterDesc.ScissorEnable = FALSE;
    if (FAILED(device->CreateRasterizerState(&rasterDesc, rasterState.put()))) {
        logger::error("[LBF] cube: could not create rasterizer state");
        return;
    }

    D3D11_BUFFER_DESC constantBufferDesc{};
    constantBufferDesc.Usage = D3D11_USAGE_DYNAMIC;
    constantBufferDesc.ByteWidth = sizeof(FaceConstants);
    constantBufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    constantBufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&constantBufferDesc, nullptr, faceCB.put()))) {
        logger::error("[LBF] cube: could not create face constant buffer");
        return;
    }

    D3D11_BUFFER_DESC previewBufferDesc{};
    previewBufferDesc.Usage = D3D11_USAGE_DYNAMIC;
    previewBufferDesc.ByteWidth = 16;
    previewBufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    previewBufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&previewBufferDesc, nullptr, previewCB.put()))) {
        logger::error("[LBF] cube: could not create preview constant buffer");
        return;
    }

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (FAILED(device->CreateSamplerState(&samplerDesc, previewSampler.put()))) {
        logger::error("[LBF] cube: could not create preview sampler");
        return;
    }

    D3D11_BUFFER_DESC bufDesc{};
    bufDesc.ByteWidth = sizeof(OccluderLight) * kMaxOccluders;
    bufDesc.Usage = D3D11_USAGE_DYNAMIC;
    bufDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bufDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bufDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bufDesc.StructureByteStride = sizeof(OccluderLight);
    if (FAILED(device->CreateBuffer(&bufDesc, nullptr, occluderBuffer.put()))) {
        logger::error("[LBF] cube: could not create occluder buffer");
        return;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC bufSRV{};
    bufSRV.Format = DXGI_FORMAT_UNKNOWN;
    bufSRV.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    bufSRV.Buffer.FirstElement = 0;
    bufSRV.Buffer.NumElements = kMaxOccluders;
    if (FAILED(device->CreateShaderResourceView(occluderBuffer.get(), &bufSRV, occluderSRV.put()))) {
        logger::error("[LBF] cube: could not create occluder SRV");
        return;
    }
    bindDirty = true;
    UploadOccluders();
}

void CubeDepthMap::SetOccluder(std::uint32_t a_slot, const RE::NiPoint3& a_worldPos, float a_radius) {
    if (a_slot >= kMaxOccluders) return;
    occluders[a_slot] = {a_worldPos.x,
                         a_worldPos.y,
                         a_worldPos.z,
                         a_radius,
                         a_slot,
                         1u,
                         {Manager::g_softness.load(), static_cast<float>(Manager::g_debugView.load())}};
    UploadOccluders();
}

void CubeDepthMap::ClearOccluder(std::uint32_t a_slot) {
    if (a_slot >= kMaxOccluders) return;
    occluders[a_slot] = {};
    UploadOccluders();
}

void CubeDepthMap::UploadOccluders() {
    ID3D11DeviceContext* context = GetD3DContext();
    if (context == nullptr || occluderBuffer.get() == nullptr) return;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(occluderBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        logger::error("[LBF] cube: occluder buffer map failed");
        return;
    }
    std::memcpy(mapped.pData, occluders, sizeof(occluders));
    context->Unmap(occluderBuffer.get(), 0);
}

void CubeDepthMap::AdvanceFrame() { ++frameId; }

void CubeDepthMap::NotifySetupGeometry() { ++setupGeometryCalls; }

void CubeDepthMap::RefreshOccluders() {
    if (!initialized || !Manager::g_featureEnabled.load()) return;
    if (frameId == lastRefreshFrameId) {
        return;
    }
    lastRefreshFrameId = frameId;

    const auto active = Manager::GetActiveLights();
    std::array<OccluderLight, kMaxOccluders> refreshed{};
    // The registry mutex is held for the scan; dereference light only inside it.
    Manager::g_registry.ForEach([&](RE::NiLight* a_light, const Manager::Entry& a_entry) {
        if (a_light == nullptr || active.find(a_light) == active.end()) {
            return;
        }
        if (!a_entry.built || !a_entry.hasSlot) {
            return;
        }
        if (a_entry.cubeSlot >= kMaxOccluders) {
            return;
        }
        // PositionWS stays the position the cube was built at (builtPosition); re-anchoring
        // it to a moved light would sample the cube from the wrong origin.
        const RE::NiPoint3& position = a_entry.builtPosition;
        refreshed[a_entry.cubeSlot] = {position.x,
                                       position.y,
                                       position.z,
                                       a_entry.builtRadius,
                                       a_entry.cubeSlot,
                                       1u,
                                       {Manager::g_softness.load(), static_cast<float>(Manager::g_debugView.load())}};
    });

    std::memcpy(occluders, refreshed.data(), sizeof(occluders));
    UploadOccluders();
    ++occluderRefreshes;
}

void CubeDepthMap::BindForLighting() {
    if (!initialized || !Manager::g_featureEnabled.load()) return;

    if (Manager::g_bindEveryDraw.load()) {
        BindLightingResources();
        return;
    }

    if (boundFrameId == frameId && !bindDirty) return;

    BindLightingResources();
}

void CubeDepthMap::BindLightingResources() {
    ID3D11DeviceContext* context = GetD3DContext();
    if (context == nullptr) return;

    ID3D11ShaderResourceView* views[2] = {cubeSRV.get(), occluderSRV.get()};
    context->PSSetShaderResources(kLbfFirstSlot, 2, views);
    boundFrameId = frameId;
    bindDirty = false;
    ++actualBinds;
}

void CubeDepthMap::TickCounters(bool a_debugEnabled) {
    if (!a_debugEnabled) {
        setupGeometryCalls = 0;
        actualBinds = 0;
        occluderRefreshes = 0;
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - lastCounterLog < std::chrono::seconds(1)) return;

    logger::info("[LBF] counters/s setupGeometry={} binds={} frame={} boundFrame={} dirty={} occluderRefreshes={}",
                 setupGeometryCalls, actualBinds, frameId, boundFrameId, bindDirty ? 1u : 0u, occluderRefreshes);
    setupGeometryCalls = 0;
    actualBinds = 0;
    occluderRefreshes = 0;
    lastCounterLog = now;
}

void CubeDepthMap::CreateLayerSRVs(RE::NiLight* a_light, std::uint32_t a_slot, std::uint32_t a_generation) {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) return;

    ID3D11Device* device = GetD3DDevice();
    if (device == nullptr) return;

    if (cubeTexture.get() == nullptr) {
        logger::error("[LBF] cube: CreateLayerSRVs called before cube texture exists slot={}", a_slot);
        return;
    }

    for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
        viewDesc.Format = DXGI_FORMAT_R32_FLOAT;
        viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        viewDesc.Texture2DArray.MostDetailedMip = 0;
        viewDesc.Texture2DArray.MipLevels = 1;
        viewDesc.Texture2DArray.FirstArraySlice = a_slot * kCubeFaces + face;
        viewDesc.Texture2DArray.ArraySize = 1;
        const HRESULT hr = device->CreateShaderResourceView(cubeTexture.get(), &viewDesc, slotSRVs[a_slot][face].put());
        if (FAILED(hr)) {
            LogThrottled(a_light, a_generation, [&] {
                logger::error("[LBF] cube: layer SRV slot={} face={} hr={:#010x}", a_slot, face,
                              static_cast<unsigned int>(hr));
            });
        }
    }
}

std::uint32_t CubeDepthMap::AcquireSlot(RE::NiLight* a_light, std::uint32_t a_generation) {
    const std::lock_guard<std::mutex> lock(slotMutex);
    for (std::uint32_t slot = 0; slot < maxLights; ++slot) {
        if (slotOwner[slot] == nullptr) {
            slotOwner[slot] = a_light;
            return slot;
        }
        if (slotOwner[slot] == a_light) {
            return slot;
        }
    }
    return kNoSlot;
}

bool CubeDepthMap::HasFreeSlot() {
    const std::lock_guard<std::mutex> lock(slotMutex);
    for (std::uint32_t slot = 0; slot < maxLights; ++slot) {
        if (slotOwner[slot] == nullptr) {
            return true;
        }
    }
    return false;
}

void CubeDepthMap::ReleaseSlot(RE::NiLight* a_light) {
    const std::lock_guard<std::mutex> lock(slotMutex);
    for (std::uint32_t slot = 0; slot < maxLights; ++slot) {
        if (slotOwner[slot] == a_light) {
            slotOwner[slot] = nullptr;
            for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
                slotSRVs[slot][face] = nullptr;
                ClearOccluder(slot);
            }
            ForgetFailures(a_light);
            bindDirty = true;
        }
    }
}

bool CubeDepthMap::RenderCube(std::uint32_t a_slot, const RE::NiPoint3& a_lightPosition, float a_radius,
                              const std::vector<TempShape>& a_shapes) {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) return false;
    ID3D11DeviceContext* context = GetD3DContext();
    if (context == nullptr) return false;
    if (faceCB.get() == nullptr || depthState.get() == nullptr || rasterState.get() == nullptr ||
        depthInputLayout.get() == nullptr || depthVS.get() == nullptr || depthPS.get() == nullptr) {
        return false;
    }

    ScopedState state(context);

    ID3D11ShaderResourceView* nullSRV = nullptr;
    context->PSSetShaderResources(0, 1, &nullSRV);

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<UINT>(cubeSize);
    viewport.Height = static_cast<UINT>(cubeSize);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;

    FaceConstants constants{};
    constants.Radius = a_radius;
    constants.Contrast = 1.0f;

    ID3D11Buffer* constantBuffer = faceCB.get();

    for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
        constants.ViewProj = BuildFaceViewProj(static_cast<int>(face), a_radius);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(faceCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            logger::error("[LBF] cube: Map failed for face {}", face);
            return false;
        }
        std::memcpy(mapped.pData, &constants, sizeof(constants));
        context->Unmap(faceCB.get(), 0);

        ID3D11RenderTargetView* nullRenderTarget = nullptr;
        ID3D11DepthStencilView* dsv = faceDSVs[a_slot * kCubeFaces + face].get();
        context->OMSetRenderTargets(0, &nullRenderTarget, dsv);
        context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);

        context->RSSetViewports(1, &viewport);
        context->OMSetDepthStencilState(depthState.get(), 0);
        context->RSSetState(rasterState.get());
        context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        context->IASetInputLayout(depthInputLayout.get());
        context->VSSetShader(depthVS.get(), nullptr, 0);
        context->PSSetShader(depthPS.get(), nullptr, 0);
        context->VSSetConstantBuffers(0, 1, &constantBuffer);
        context->PSSetConstantBuffers(0, 1, &constantBuffer);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        for (const auto& shape : a_shapes) {
            UINT stride = sizeof(DirectX::SimpleMath::Vector3);
            UINT offset = 0;
            ID3D11Buffer* vb = shape.vertexBuffer.get();
            context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
            context->IASetIndexBuffer(shape.indexBuffer.get(), DXGI_FORMAT_R16_UINT, 0);
            context->DrawIndexed(shape.indexCount, 0, 0);
        }
    }

    bindDirty = true;
    return true;
}

bool CubeDepthMap::EnsureReadbackTexture() {
    if (readbackTexture) {
        return true;
    }
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) return false;
    ID3D11Device* device = GetD3DDevice();
    if (device == nullptr) return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = cubeSize;
    desc.Height = cubeSize;
    desc.MipLevels = 1;
    desc.ArraySize = kCubeFaces;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, readbackTexture.put()))) {
        logger::error("[LBF] cube: readback texture creation failed");
        return false;
    }
    return true;
}

void CubeDepthMap::ReadBackFaceCenters(std::uint32_t a_slot, RE::NiLight* a_light) {
    if (!Manager::g_debugCounters.load()) return;
    if (!EnsureReadbackTexture()) return;
    ID3D11DeviceContext* context = GetD3DContext();
    if (context == nullptr) return;

    for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
        context->CopySubresourceRegion(readbackTexture.get(), face, 0, 0, 0, cubeTexture.get(),
                                       a_slot * kCubeFaces + face, nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(readbackTexture.get(), face, D3D11_MAP_READ, 0, &mapped))) {
            logger::error("[LBF] cube: readback map failed slot={} face={}", a_slot, face);
            continue;
        }
        const std::uint8_t* row = static_cast<const std::uint8_t*>(mapped.pData) +
                                      (cubeSize / 2) * mapped.RowPitch;
        const float* center = reinterpret_cast<const float*>(row + (cubeSize / 2) * sizeof(float));
        logger::info("cube face readback ptr={:x} slot={} face={} value={:.6f}",
                     reinterpret_cast<std::uintptr_t>(a_light), a_slot, kFaces[face].Name, *center);
        context->Unmap(readbackTexture.get(), face);
    }
}

bool CubeDepthMap::EnsurePreviewTextures() {
    bool all = true;
    for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
        if (previewSRVs[face].get() == nullptr) {
            all = false;
            break;
        }
    }
    if (all) {
        return true;
    }
    ReleasePreviews();

    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) return false;
    ID3D11Device* device = GetD3DDevice();
    if (device == nullptr) return false;

    for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
        D3D11_TEXTURE2D_DESC textureDesc{};
        textureDesc.Width = cubeSize;
        textureDesc.Height = cubeSize;
        textureDesc.MipLevels = 1;
        textureDesc.ArraySize = 1;
        textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        textureDesc.SampleDesc.Count = 1;
        textureDesc.Usage = D3D11_USAGE_DEFAULT;
        textureDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&textureDesc, nullptr, previewTextures[face].put()))) {
            logger::error("[LBF] cube: could not create preview texture face {}", face);
            Manager::g_failed.store(true);
            return false;
        }

        D3D11_RENDER_TARGET_VIEW_DESC renderTargetDesc{};
        renderTargetDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        renderTargetDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        renderTargetDesc.Texture2D.MipSlice = 0;
        if (FAILED(device->CreateRenderTargetView(previewTextures[face].get(), &renderTargetDesc,
                                                  previewRTVs[face].put()))) {
            logger::error("[LBF] cube: could not create preview RTV face {}", face);
            Manager::g_failed.store(true);
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC shaderResourceDesc{};
        shaderResourceDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        shaderResourceDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        shaderResourceDesc.Texture2D.MostDetailedMip = 0;
        shaderResourceDesc.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(previewTextures[face].get(), &shaderResourceDesc,
                                                    previewSRVs[face].put()))) {
            logger::error("[LBF] cube: could not create preview SRV face {}", face);
            Manager::g_failed.store(true);
            return false;
        }
    }

    return true;
}

bool CubeDepthMap::RenderPreviews(std::uint32_t a_slot, float a_contrast) {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (renderer == nullptr) return false;
    ID3D11DeviceContext* context = GetD3DContext();
    if (context == nullptr) return false;
    if (previewVS.get() == nullptr || previewPS.get() == nullptr || previewCB.get() == nullptr ||
        previewSampler.get() == nullptr) {
        return false;
    }

    ScopedState state(context);

    struct PreviewConstants {
        float Contrast;
        float Pad[3];
    };
    static_assert(sizeof(PreviewConstants) == 16, "PreviewConstants must be 16 bytes");

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<UINT>(cubeSize);
    viewport.Height = static_cast<UINT>(cubeSize);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;

    PreviewConstants constants{};
    constants.Contrast = a_contrast;

    ID3D11Buffer* constantBuffer = previewCB.get();

    for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(previewCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            logger::error("[LBF] cube: preview Map failed face {}", face);
            Manager::g_failed.store(true);
            return false;
        }
        std::memcpy(mapped.pData, &constants, sizeof(constants));
        context->Unmap(previewCB.get(), 0);

        ID3D11RenderTargetView* renderTarget = previewRTVs[face].get();
        context->OMSetRenderTargets(1, &renderTarget, nullptr);
        context->RSSetViewports(1, &viewport);
        context->OMSetDepthStencilState(nullptr, 0);
        context->RSSetState(rasterState.get());
        context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        context->IASetInputLayout(nullptr);
        context->VSSetShader(previewVS.get(), nullptr, 0);
        context->PSSetShader(previewPS.get(), nullptr, 0);
        context->VSSetConstantBuffers(1, 1, &constantBuffer);
        context->PSSetConstantBuffers(1, 1, &constantBuffer);

        ID3D11ShaderResourceView* depthTexture = slotSRVs[a_slot][face].get();
        ID3D11ShaderResourceView* textures[] = {depthTexture};
        context->PSSetShaderResources(0, 1, textures);
        ID3D11SamplerState* sampler = previewSampler.get();
        ID3D11SamplerState* samplers[] = {sampler};
        context->PSSetSamplers(0, 1, samplers);

        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->Draw(3, 0);
    }

    return true;
}

void CubeDepthMap::UpdatePreviews(bool a_uiOpen, RE::NiLight* a_selected, float a_contrast) {
    if (!a_uiOpen || a_selected == nullptr) {
        ReleasePreviews();
        return;
    }
    if (!initialized) {
        return;
    }

    Manager::Entry entry{};
    if (!Manager::GetEntry(a_selected, entry) || !entry.built || entry.cubeSlot >= maxLights ||
        slotOwner[entry.cubeSlot] != a_selected) {
        ReleasePreviews();
        return;
    }

    if (previewLight != a_selected || !previewValid || previewContrast != a_contrast) {
        if (!EnsurePreviewTextures()) {
            return;
        }
        previewLight = a_selected;
        previewContrast = a_contrast;
        previewValid = false;
    }

    if (previewValid) {
        return;
    }

    if (RenderPreviews(entry.cubeSlot, a_contrast)) {
        previewValid = true;
    }
}

void CubeDepthMap::ReleasePreviews() {
    const bool hasCurrent = previewLight != nullptr || previewValid || previewTextures[0].get() != nullptr ||
                            previewSRVs[0].get() != nullptr;
    if (hasCurrent) {
        if (pendingFrames != 0) {
            pendingTextures = {};
            pendingSRVs = {};
            pendingFrames = 0;
        }
        for (std::uint32_t face = 0; face < kCubeFaces; ++face) {
            pendingTextures[face] = previewTextures[face];
            pendingSRVs[face] = previewSRVs[face];
        }
        previewTextures = {};
        previewRTVs = {};
        previewSRVs = {};
        previewLight = nullptr;
        previewContrast = 0.0f;
        previewValid = false;
        pendingFrames = 2;
    } else {
        previewTextures = {};
        previewRTVs = {};
        previewSRVs = {};
        previewLight = nullptr;
        previewContrast = 0.0f;
        previewValid = false;
    }
}

void CubeDepthMap::TickPendingPreviewRelease() {
    if (pendingFrames == 0) return;
    if (pendingFrames > 1) {
        --pendingFrames;
        return;
    }
    pendingTextures = {};
    pendingSRVs = {};
    pendingFrames = 0;
}

ID3D11ShaderResourceView* CubeDepthMap::GetPreviewSRV(std::uint32_t a_face) const {
    if (a_face >= kCubeFaces) return nullptr;
    return previewSRVs[a_face].get();
}
void CubeDepthMap::Configure(std::uint32_t a_maxLights, std::uint32_t a_cubeSize) {
    maxLights = a_maxLights < 1 ? 1 : (a_maxLights > kCubeMaxLights ? kCubeMaxLights : a_maxLights);
    if (a_cubeSize != 256) {
        logger::warn("[LBF] cube: CubeSize={} unsupported, using 256", a_cubeSize);
    }
    cubeSize = 256;
}
