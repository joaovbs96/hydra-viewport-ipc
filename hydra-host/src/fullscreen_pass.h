// A fragment shader over the whole of a texture. The pipeline is kept: OpenUSD's HdxFullscreenShader makes its own
// again at every draw without a resolve texture, and HgiGL never frees the vertex array of a pipeline.
#pragma once
#include <pxr/pxr.h>
#include <pxr/imaging/hgi/buffer.h>
#include <pxr/imaging/hgi/graphicsPipeline.h>
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/imaging/hgi/resourceBindings.h>
#include <pxr/imaging/hgi/sampler.h>
#include <pxr/imaging/hgi/shaderFunctionDesc.h>
#include <pxr/imaging/hgi/shaderProgram.h>
#include <pxr/imaging/hgi/texture.h>

#include <cstdint>
#include <vector>

class FullscreenPass {
public:
    // `fragment`: the code with its name, its textures and its constants, `constantBytes` of them. Its input is uvOut,
    // its output hd_FragColor.
    FullscreenPass(PXR_NS::Hgi *hgi, PXR_NS::HgiShaderFunctionDesc fragment, uint32_t constantBytes);
    ~FullscreenPass();
    FullscreenPass(FullscreenPass const &) = delete;
    FullscreenPass &operator=(FullscreenPass const &) = delete;

    // Replaces every pixel of `target`. `sources`: in the order of the shader's textures. Draws nothing when the
    // shader did not compile, which was reported once.
    void Draw(std::vector<PXR_NS::HgiTextureHandle> const &sources, PXR_NS::HgiTextureHandle const &target,
              void const *constants);

private:
    void _BindSources(std::vector<PXR_NS::HgiTextureHandle> const &sources);
    void _MakePipeline(PXR_NS::HgiTextureDesc const &target);

    PXR_NS::Hgi *_hgi;
    PXR_NS::HgiGraphicsPipelineDesc _desc;
    PXR_NS::HgiGraphicsPipelineHandle _pipeline;  // for targets of the format and the usage in _desc
    PXR_NS::HgiBufferHandle _vertices;
    PXR_NS::HgiSamplerHandle _sampler;
    std::vector<PXR_NS::HgiTextureHandle> _sources;  // that _bindings names
    PXR_NS::HgiResourceBindingsHandle _bindings;
};
