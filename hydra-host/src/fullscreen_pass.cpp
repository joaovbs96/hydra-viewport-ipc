#include "fullscreen_pass.h"

#include <pxr/base/tf/diagnostic.h>
#include <pxr/imaging/hgi/graphicsCmds.h>
#include <pxr/imaging/hgi/graphicsCmdsDesc.h>
#include <pxr/imaging/hgi/shaderFunction.h>

#include <utility>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {
struct Vertex { float position[4], uv[2]; };
// One triangle around the whole target; what lies outside is cut off.
constexpr Vertex kVertices[] = {{{-1, 3, 0, 1}, {0, 2}}, {{-1, -1, 0, 1}, {0, 0}}, {{3, -1, 0, 1}, {2, 0}}};
}  // namespace

FullscreenPass::FullscreenPass(Hgi *hgi, HgiShaderFunctionDesc fragment, uint32_t constantBytes) : _hgi(hgi)
{
    _desc.debugName = fragment.debugName;
    HgiShaderFunctionDesc vertex;
    vertex.debugName = _desc.debugName + " vertex";
    vertex.shaderStage = HgiShaderStageVertex;
    // The names of the inputs and outputs follow OpenUSD's HdxFullscreenShader.
    HgiShaderFunctionAddStageInput(&vertex, "position", "vec4", "position");
    HgiShaderFunctionAddStageInput(&vertex, "uvIn", "vec2");
    HgiShaderFunctionAddStageOutput(&vertex, "gl_Position", "vec4", "position");
    HgiShaderFunctionAddStageOutput(&vertex, "uvOut", "vec2");
    vertex.shaderCode = "void main(void) { gl_Position = position; uvOut = uvIn; }";
    fragment.shaderStage = HgiShaderStageFragment;
    HgiShaderFunctionAddStageInput(&fragment, "uvOut", "vec2");
    HgiShaderFunctionAddStageOutput(&fragment, "hd_FragColor", "vec4", "color");

    HgiShaderProgramDesc program;
    program.debugName = _desc.debugName;
    program.shaderFunctions = {_hgi->CreateShaderFunction(vertex), _hgi->CreateShaderFunction(fragment)};
    _desc.shaderProgram = _hgi->CreateShaderProgram(program);
    if (!_desc.shaderProgram->IsValid()) {
        std::string errors = _desc.shaderProgram->GetCompileErrors();
        for (HgiShaderFunctionHandle const &f : program.shaderFunctions) errors += f->GetCompileErrors();
        TF_RUNTIME_ERROR("%s: %s", _desc.debugName.c_str(), errors.c_str());
    }

    HgiVertexAttributeDesc position, uv;
    position.format = HgiFormatFloat32Vec4;
    position.offset = 0;
    position.shaderBindLocation = 0;
    uv.format = HgiFormatFloat32Vec2;
    uv.offset = sizeof(Vertex::position);
    uv.shaderBindLocation = 1;
    HgiVertexBufferDesc layout;
    layout.bindingIndex = 0;
    layout.vertexStride = sizeof(Vertex);
    layout.vertexAttributes = {position, uv};
    _desc.primitiveType = HgiPrimitiveTypeTriangleList;
    _desc.vertexBuffers = {layout};
    _desc.depthState.depthTestEnabled = false;
    _desc.depthState.depthWriteEnabled = false;
    _desc.depthState.stencilTestEnabled = false;
    _desc.multiSampleState.multiSampleEnable = false;
    _desc.multiSampleState.alphaToCoverageEnable = false;
    _desc.rasterizationState.cullMode = HgiCullModeNone;
    _desc.shaderConstantsDesc.byteSize = constantBytes;
    _desc.shaderConstantsDesc.stageUsage = HgiShaderStageFragment;
    HgiAttachmentDesc color;
    color.loadOp = HgiAttachmentLoadOpDontCare;
    color.storeOp = HgiAttachmentStoreOpStore;
    _desc.colorAttachmentDescs = {color};

    HgiBufferDesc vertices;
    vertices.debugName = _desc.debugName + " triangle";
    vertices.usage = HgiBufferUsageVertex;
    vertices.byteSize = sizeof(kVertices);
    vertices.vertexStride = sizeof(Vertex);
    vertices.initialData = kVertices;
    _vertices = _hgi->CreateBuffer(vertices);
    HgiSamplerDesc sampler;  // the nearest texel, for textures without smaller levels
    sampler.debugName = _desc.debugName;
    sampler.maxAnisotropy = 1;
    _sampler = _hgi->CreateSampler(sampler);
}

FullscreenPass::~FullscreenPass()
{
    if (_pipeline) _hgi->DestroyGraphicsPipeline(&_pipeline);
    if (_bindings) _hgi->DestroyResourceBindings(&_bindings);
    _hgi->DestroySampler(&_sampler);
    _hgi->DestroyBuffer(&_vertices);
    for (HgiShaderFunctionHandle f : _desc.shaderProgram->GetShaderFunctions()) _hgi->DestroyShaderFunction(&f);
    _hgi->DestroyShaderProgram(&_desc.shaderProgram);
}

void FullscreenPass::_MakePipeline(HgiTextureDesc const &target)
{
    HgiAttachmentDesc &color = _desc.colorAttachmentDescs[0];
    if (_pipeline && color.format == target.format && color.usage == target.usage) return;
    if (_pipeline) _hgi->DestroyGraphicsPipeline(&_pipeline);
    color.format = target.format;
    color.usage = target.usage;
    _pipeline = _hgi->CreateGraphicsPipeline(_desc);
}

void FullscreenPass::_BindSources(std::vector<HgiTextureHandle> const &sources)
{
    if (_bindings && _sources == sources) return;
    if (_bindings) _hgi->DestroyResourceBindings(&_bindings);
    HgiResourceBindingsDesc bindings;
    bindings.debugName = _desc.debugName;
    for (size_t i = 0; i < sources.size(); ++i) {
        HgiTextureBindDesc texture;
        texture.bindingIndex = uint32_t(i);
        texture.stageUsage = HgiShaderStageFragment;
        texture.resourceType = HgiBindResourceTypeCombinedSamplerImage;
        texture.textures = {sources[i]};
        texture.samplers = {_sampler};
        bindings.textures.push_back(std::move(texture));
    }
    _bindings = _hgi->CreateResourceBindings(bindings);
    _sources = sources;
}

void FullscreenPass::Draw(std::vector<HgiTextureHandle> const &sources, HgiTextureHandle const &target,
                          void const *constants)
{
    if (!_desc.shaderProgram->IsValid()) return;
    _MakePipeline(target->GetDescriptor());
    _BindSources(sources);
    HgiGraphicsCmdsDesc desc;
    desc.colorAttachmentDescs = _desc.colorAttachmentDescs;
    desc.colorTextures = {target};
    GfVec3i const &size = target->GetDescriptor().dimensions;
    HgiGraphicsCmdsUniquePtr commands = _hgi->CreateGraphicsCmds(desc);
    commands->PushDebugGroup(_desc.debugName.c_str());
    commands->BindPipeline(_pipeline);
    commands->SetViewport(GfVec4i(0, 0, size[0], size[1]));
    commands->BindResources(_bindings);
    commands->SetConstantValues(_pipeline, HgiShaderStageFragment, 0, _desc.shaderConstantsDesc.byteSize, constants);
    commands->BindVertexBuffers({{_vertices, 0, 0}});
    commands->Draw(3, 0, 1, 0);
    commands->PopDebugGroup();
    _hgi->SubmitCmds(commands.get());
}
