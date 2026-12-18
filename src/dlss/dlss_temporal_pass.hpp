#pragma once

#include "dlss/dlss_pipeline_state.hpp"
#include "dlss/dlss_scene.hpp"
#include "dlss/dlss_textures.hpp"
#include "dlss/neural_renderer.hpp"
#include "game/scene_camera.hpp"
#include "upscaling/super_resolution_backend.hpp"

#include <d3d11_1.h>

#include <memory>

namespace fallout76::dlssFrameGen {

enum class DlssState {
    off,
    waitingForTemporalAa,
    active,
    failed,
};

struct DlssStatus {
    DlssState state = DlssState::off;
    HRESULT result = S_OK;
    const char* detail = "TAA draw";
    UINT renderWidth = 0;
    UINT renderHeight = 0;
    UINT outputWidth = 0;
    UINT outputHeight = 0;
    // NGX output size when it differs from the output (Supersample), else 0
    UINT reconstructionWidth = 0;
    UINT reconstructionHeight = 0;
};

// DLSS 5 active on the last evaluated frame; result holds the failure that stopped it
struct NeuralStatus {
    bool active = false;
    HRESULT result = S_OK;
};

namespace dlss {
[[nodiscard]] DlssStatus status() noexcept;
[[nodiscard]] NeuralStatus neuralStatus() noexcept;
// Plugins\upscalers\dlss_nr\nvngx_dlssnr.dll exists and the adapter is NVIDIA
[[nodiscard]] bool isNeuralRenderingAvailable() noexcept;
void reportSetupFailure(HRESULT result) noexcept;
}

// native TAA stays on for jitter and history; DLAA reads pre-TAA scene and replaces only the scene
// output after that draw
class DlssTemporalPass final {
public:
    ~DlssTemporalPass();
    static bool beforeDraw(ID3D11DeviceContext* context, void* userData) noexcept;
    static void afterDraw(ID3D11DeviceContext* context, void* userData) noexcept;
    void beginPresentedFrame(std::uint32_t width, std::uint32_t height) noexcept;
    void reset() noexcept;

private:
    class StateScope;
    void evaluate(ID3D11DeviceContext* context) noexcept;
    // sets render size; false while the game's targets don't match the mode
    [[nodiscard]] bool selectRenderSize(UINT& activeWidth, UINT& activeHeight) noexcept;
    // reads scene textures and camera; false if either is missing, status already set
    [[nodiscard]] bool readSceneInputs(ID3D11DeviceContext* context, UINT activeWidth,
        UINT activeHeight, DlssScene& scene) noexcept;
    [[nodiscard]] SuperResolutionFrame makeFrame() noexcept;
    // camera motion constants; refine stays 0 on history reset or no usable previous camera
    [[nodiscard]] CameraMotion makeCameraMotion(bool reset) const noexcept;
    // converts inputs, runs backend and DLSS 5, converts result into textures_.output(). Inside a
    // StateScope.
    [[nodiscard]] HRESULT upscale(ID3D11DeviceContext* context, const DlssScene& scene) noexcept;
    void copyScene(ID3D11DeviceContext* context) noexcept;
    void fail(HRESULT result) noexcept;
    void reportSceneMismatch(ID3D11DeviceContext* context, DlssSceneMismatch mismatch) noexcept;
    [[nodiscard]] HRESULT prepareContext(ID3D11DeviceContext* context) noexcept;
    // DLSS 5 on the upscaled image; returns `upscaled` on failure
    [[nodiscard]] ID3D11Texture2D* applyNeuralRendering(ID3D11DeviceContext* context,
        const SuperResolutionFrame& frame, ID3D11Texture2D* upscaled) noexcept;

    // created from provider_ on first use, replaced when the provider changes
    std::unique_ptr<SuperResolutionBackend> backend_;
    std::unique_ptr<NeuralRenderer> neural_;
    NeuralRenderingSettings neuralSettings_;
    HRESULT neuralResult_ = S_OK;
    bool neuralFailed_ = false;
    UpscalingProvider provider_ = UpscalingProvider::dlss;
    LARGE_INTEGER previousEvaluation_{};
    DlssTextures textures_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    DlssPipelineState pipelineState_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> scene_;
    SceneCamera previousCamera_{};
    SceneCamera pendingCamera_{};
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::uint32_t renderWidth_ = 0;
    std::uint32_t renderHeight_ = 0;
    std::uint32_t reconstructionWidth_ = 0;
    std::uint32_t reconstructionHeight_ = 0;
    SuperResolutionMode mode_ = SuperResolutionMode::off;
    std::uint32_t preset_ = 0;
    float sharpness_ = 0.0f;
    std::uint32_t loggedSceneMismatches_ = 0;
    std::uint32_t framesWithoutTaa_ = 0;
    bool cameraFailureLogged_ = false;
    bool targetMismatchLogged_ = false;
    bool sawTaaDraw_ = false;
    bool enabled_ = false;
    bool attempted_ = false;
    bool outputReady_ = false;
    bool completedFrame_ = false;
    bool resetPending_ = true;
    bool hasPreviousCamera_ = false;
    bool failed_ = false;
};

}
