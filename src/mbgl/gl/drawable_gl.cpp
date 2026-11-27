#include <mbgl/renderer/terrain_perf_diagnostic.hpp>
#include <mbgl/gl/drawable_gl.hpp>
#include <mbgl/gfx/line_drawable_data.hpp>
#if defined(__ANDROID__)
#include <mbgl/gfx/symbol_drawable_data.hpp>
#endif
#include <mbgl/gl/drawable_gl_impl.hpp>
#include <mbgl/gl/texture2d.hpp>
#include <mbgl/gl/upload_pass.hpp>
#include <mbgl/gl/vertex_array.hpp>
#include <mbgl/gl/vertex_attribute_gl.hpp>
#include <mbgl/gl/vertex_buffer_resource.hpp>
#include <mbgl/shaders/segment.hpp>
#include <mbgl/shaders/gl/shader_program_gl.hpp>
#include <mbgl/util/instrumentation.hpp>
#include <mbgl/util/logging.hpp>

#include <atomic>
#include <cmath>

namespace mbgl {
namespace gl {

DrawableGL::DrawableGL(std::string name_)
    : Drawable(std::move(name_)),
      impl(std::make_unique<Impl>()) {}

DrawableGL::~DrawableGL() {
    impl->attributeBuffers.clear();
}

void DrawableGL::draw(PaintParameters& parameters) const {
    MLN_TRACE_FUNC();

    if (isCustom) {
        return;
    }

    auto& context = static_cast<gl::Context&>(parameters.context);

    if (shader) {
        const auto& shaderGL = static_cast<const ShaderProgramGL&>(*shader);
        if (shaderGL.getGLProgramID() != context.program.getCurrentValue()) {
            context.program = shaderGL.getGLProgramID();
        }
    }
    if (!shader || context.program.getCurrentValue() == 0) {
        mbgl::Log::Warning(Event::General, "Missing shader for drawable " + util::toString(getID()) + "/" + getName());
        assert(false);
        return;
    }

    // Tweakers run before final terrain. Bind visibility inputs here so no
    // drawable retains or samples a previous frame's depth snapshot.
    const bool hasTerrainOcclusionBlock = static_cast<const ShaderProgramGL&>(*shader).usesTerrainSymbolOcclusion();
    const auto terrainDepthSampler = hasTerrainOcclusionBlock
                                         ? shader->getSamplerLocation(shaders::idSymbolTerrainDepthTexture)
                                         : std::nullopt;
    gl::Texture2D* terrainDepthTexture = nullptr;
    shaders::SymbolTerrainOcclusionUBO terrainOcclusion;
#if defined(__ANDROID__)
    const bool terrainSymbol = parameters.activeTerrain && getIs3D() &&
                               dynamic_cast<const gfx::SymbolDrawableData*>(getData().get());
    if (terrainSymbol && terrainDepthSampler && parameters.terrainSymbolDepthTexture &&
        std::isfinite(parameters.terrainSymbolDepthEpsilon) && parameters.terrainSymbolDepthEpsilon >= 0.0f) {
        auto* texture = static_cast<gl::Texture2D*>(parameters.terrainSymbolDepthTexture.get());
        if (texture->getTextureID() != 0 && !texture->getSize().isEmpty()) {
            terrainDepthTexture = texture;
            terrainOcclusion.enabled = 1;
            terrainOcclusion.depthEpsilon = parameters.terrainSymbolDepthEpsilon;
        }
    }
#endif
    if (terrainDepthSampler &&
        (!impl->terrainSymbolOcclusion ||
         impl->terrainSymbolOcclusion->enabled != terrainOcclusion.enabled ||
         impl->terrainSymbolOcclusion->depthEpsilon != terrainOcclusion.depthEpsilon ||
         !impl->uniformBuffers.get(shaders::idSymbolTerrainOcclusionUBO))) {
        terrain_perf::Scope terrainPerf(terrain_perf::Phase::SymbolUBO);
        terrain_perf::count(impl->uniformBuffers.get(shaders::idSymbolTerrainOcclusionUBO)
                                ? terrain_perf::Counter::UBOUpdate : terrain_perf::Counter::UBOCreate);
        impl->uniformBuffers.createOrUpdate(shaders::idSymbolTerrainOcclusionUBO, &terrainOcclusion, context);
        impl->terrainSymbolOcclusion = terrainOcclusion;
    }

    if (enableDepth) {
        auto depthMode = getIs3D() ? parameters.depthModeFor3D()
                                   : parameters.depthModeForSublayer(getSubLayerIndex(), getDepthType());
        // Terrain-lifted lines test against the terrain but never write depth:
        // overlapping strokes keep painter's order like the flat map.
        if (getIs3D() && dynamic_cast<const gfx::LineDrawableData*>(getData().get())) {
            depthMode.mask = gfx::DepthMaskType::ReadOnly;
        }
#if defined(__ANDROID__)
        if (terrainSymbol) {
            // A valid snapshot decides visibility once at the geographic
            // anchor. Per-fragment testing would slice billboards into the
            // adjacent slope. Without it, retain the prior depth test.
            depthMode.mask = getDepthType();
            if (terrainDepthTexture) {
                depthMode.func = gfx::DepthFunctionType::Always;
                depthMode.mask = gfx::DepthMaskType::ReadOnly;
            }
            // Symbol groups need no tile clipping; unlike mesh groups they
            // may have no stencilTiles and therefore no group-level setup.
            if (!getEnableStencil()) context.setStencilMode(gfx::StencilMode::disabled());
        }
#endif
        context.setDepthMode(depthMode);
    } else {
        context.setDepthMode(gfx::DepthMode::disabled());
    }

    // force disable depth test for debugging
    // context.setDepthMode({gfx::DepthFunctionType::Always, gfx::DepthMaskType::ReadOnly, {0,1}});

    // Layer groups handle stencil-enabled 3D drawables. Other drawables
    // must set their own mode to avoid inheriting a previous clipping mask.
    if (!is3D || !getEnableStencil()) {
        context.setStencilMode(makeStencilMode(parameters));
    }

    context.setColorMode(getColorMode());
    context.setCullFaceMode(getCullFaceMode());

    context.setScissorTest(parameters.scissorRect);

    impl->uniformBuffers.bind();
    bindTextures();
    if (terrainDepthTexture) {
        // Symbol atlases occupy at most units 0 and 1. Keep the transient
        // depth input outside Drawable::textures and its retained ownership.
        terrainDepthTexture->bind(static_cast<int32_t>(*terrainDepthSampler), 2);
    }

    for (const auto& seg : impl->segments) {
        const auto& glSeg = static_cast<DrawSegmentGL&>(*seg);
        const auto& mlSeg = glSeg.getSegment();
        if (mlSeg.indexLength > 0 && glSeg.getVertexArray().isValid()) {
            context.bindVertexArray = glSeg.getVertexArray().getID();
            context.draw(glSeg.getMode(), mlSeg.indexOffset, mlSeg.indexLength);
        }
    }
    // Unbind the VAO so that future buffer commands outside Drawable do not change the current VAO state
    context.bindVertexArray = value::BindVertexArray::Default;

    if (terrainDepthTexture) terrainDepthTexture->unbind();
    unbindTextures();
    impl->uniformBuffers.unbind();
}

void DrawableGL::setIndexData(gfx::IndexVectorBasePtr indexes, std::vector<UniqueDrawSegment> segments) {
    impl->indexes = std::move(indexes);
    impl->segments = std::move(segments);
}

void DrawableGL::updateVertexAttributes(gfx::VertexAttributeArrayPtr vertices,
                                        std::size_t vertexCount,
                                        gfx::DrawMode mode,
                                        gfx::IndexVectorBasePtr indexes,
                                        const SegmentBase* segments,
                                        std::size_t segmentCount) {
    gfx::Drawable::setVertexAttributes(std::move(vertices));
    impl->vertexCount = vertexCount;

    std::vector<std::unique_ptr<Drawable::DrawSegment>> drawSegs;
    drawSegs.reserve(segmentCount);
    for (std::size_t i = 0; i < segmentCount; ++i) {
        const auto& seg = segments[i];
        auto segCopy = SegmentBase{
            // no copy constructor
            seg.vertexOffset,
            seg.indexOffset,
            seg.vertexLength,
            seg.indexLength,
            seg.sortKey,
        };
        auto drawSeg = std::make_unique<DrawableGL::DrawSegmentGL>(
            mode, std::move(segCopy), VertexArray{{nullptr, false}});
        drawSegs.push_back(std::move(drawSeg));
    }

    impl->indexes = std::move(indexes);
    impl->segments = std::move(drawSegs);
}

void DrawableGL::setVertices(std::vector<uint8_t>&& data, std::size_t count, gfx::AttributeDataType type_) {
    impl->vertexData = std::move(data);
    impl->vertexCount = count;
    impl->vertexType = type_;
}

const gfx::UniformBufferArray& DrawableGL::getUniformBuffers() const {
    return impl->uniformBuffers;
}

gfx::UniformBufferArray& DrawableGL::mutableUniformBuffers() {
    return impl->uniformBuffers;
}

void DrawableGL::setVertexAttrId(const size_t id) {
    impl->vertexAttrId = id;
}

struct IndexBufferGL : public gfx::IndexBufferBase {
    IndexBufferGL(std::unique_ptr<gfx::IndexBuffer>&& buffer_)
        : buffer(std::move(buffer_)) {}
    ~IndexBufferGL() override = default;

    std::unique_ptr<mbgl::gfx::IndexBuffer> buffer;

    // Tells this buffer apart from one it replaced, whose GL name it may reuse.
    const std::uint64_t serial = nextSerial++;

private:
    static inline std::atomic<std::uint64_t> nextSerial{1};
};

void DrawableGL::upload(gfx::UploadPass& uploadPass) {
    if (isCustom) {
        return;
    }
    if (!shader) {
        Log::Warning(Event::General, "Missing shader for drawable " + util::toString(getID()) + "/" + getName());
        assert(false);
        return;
    }

    MLN_TRACE_FUNC();
#ifdef MLN_TRACY_ENABLE
    {
        auto str = name + "/" + (tileID ? util::toString(*tileID) : std::string());
        MLN_ZONE_STR(str);
    }
#endif

    auto& context = uploadPass.getContext();
    auto& glContext = static_cast<gl::Context&>(context);
    constexpr auto usage = gfx::BufferUsageType::StaticDraw;

    // Create an index buffer if necessary}
    if (impl->indexes && (!impl->indexes->getBuffer() || impl->indexes->getDirty())) {
        MLN_TRACE_ZONE(build indexes);
        auto indexBufferResource{
            uploadPass.createIndexBufferResource(impl->indexes->data(), impl->indexes->bytes(), usage)};
        auto indexBuffer = std::make_unique<gfx::IndexBuffer>(impl->indexes->elements(),
                                                              std::move(indexBufferResource));
        auto buffer = std::make_unique<IndexBufferGL>(std::move(indexBuffer));
        impl->indexes->setBuffer(std::move(buffer));
        impl->indexes->setDirty(false);
    }

    // Build the vertex attributes and bindings, if necessary
    if (impl->attributeBindings.empty() ||
        (vertexAttributes && (!attributeUpdateTime || vertexAttributes->isModifiedAfter(*attributeUpdateTime)))) {
        MLN_TRACE_ZONE(build attributes);

        // Apply drawable values to shader defaults
        const auto& defaults = shader->getVertexAttributes();
        const auto& overrides = *vertexAttributes;

        const auto& indexAttribute = defaults.get(impl->vertexAttrId);
        const auto vertexAttributeIndex = static_cast<std::size_t>(indexAttribute ? indexAttribute->getIndex() : -1);

        std::vector<std::unique_ptr<gfx::VertexBufferResource>> vertexBuffers;
        impl->attributeBindings = uploadPass.buildAttributeBindings(impl->vertexCount,
                                                                    impl->vertexType,
                                                                    vertexAttributeIndex,
                                                                    impl->vertexData,
                                                                    defaults,
                                                                    overrides,
                                                                    usage,
                                                                    attributeUpdateTime,
                                                                    vertexBuffers);

        impl->attributeBuffers = std::move(vertexBuffers);
    }

    // Bind a VAO for each group of vertexes described by a segment
    for (const auto& seg : impl->segments) {
        MLN_TRACE_ZONE(segment);
        auto& glSeg = static_cast<DrawSegmentGL&>(*seg);
        const auto& mlSeg = glSeg.getSegment();

        if (mlSeg.indexLength == 0) {
            continue;
        }

        for (auto& binding : impl->attributeBindings) {
            if (binding) {
                binding->vertexOffset = static_cast<uint32_t>(mlSeg.vertexOffset);
            }
        }

        if (!impl->indexes) {
            continue;
        }

        // The vertex array keeps the index buffer it was bound with, so bind a new one when
        // the index vector has replaced its buffer, as a symbol bucket does when it sorts.
        const auto& indexBuffer = static_cast<IndexBufferGL&>(*impl->indexes->getBuffer());
        if (!glSeg.getVertexArray().isValid() || glSeg.getIndexBufferSerial() != indexBuffer.serial) {
            auto vertexArray = glContext.createVertexArray();
            vertexArray.bind(glContext, *indexBuffer.buffer, impl->attributeBindings);
            assert(vertexArray.isValid());
            if (vertexArray.isValid()) {
                glSeg.setVertexArray(std::move(vertexArray));
                glSeg.setIndexBufferSerial(indexBuffer.serial);
            }
        }
    }

    const auto needsUpload = [](const auto& texture) {
        return texture && texture->needsUpload();
    };
    if (std::any_of(textures.begin(), textures.end(), needsUpload)) {
        uploadTextures();
    }

    attributeUpdateTime = util::MonotonicTimer::now();
}

gfx::ColorMode DrawableGL::makeColorMode(PaintParameters& parameters) const {
    return enableColor ? parameters.colorModeForRenderPass() : gfx::ColorMode::disabled();
}

gfx::StencilMode DrawableGL::makeStencilMode(PaintParameters& parameters) const {
    if (enableStencil) {
        if (!is3D && tileID) {
            return parameters.stencilModeForClipping(tileID->toUnwrapped());
        }
        assert(false);
    }
    return gfx::StencilMode::disabled();
}

void DrawableGL::uploadTextures() const {
    MLN_TRACE_FUNC();
    for (const auto& texture : textures) {
        if (texture) {
            texture->upload();
        }
    }
}

void DrawableGL::bindTextures() const {
    int32_t unit = 0;
    for (size_t id = 0; id < textures.size(); id++) {
        if (const auto& texture = textures[id]) {
            if (const auto& location = shader->getSamplerLocation(id)) {
                static_cast<gl::Texture2D&>(*texture).bind(static_cast<int32_t>(*location), unit++);
            }
        }
    }
}

void DrawableGL::unbindTextures() const {
    for (const auto& texture : textures) {
        if (texture) {
            static_cast<gl::Texture2D&>(*texture).unbind();
        }
    }
}

} // namespace gl
} // namespace mbgl
