#include <mbgl/mtl/texture2d.hpp>
#include <mbgl/mtl/context.hpp>
#include <mbgl/mtl/render_pass.hpp>
#include <mbgl/mtl/upload_pass.hpp>
#include <mbgl/util/logging.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>

#include <Metal/MTLDevice.hpp>
#include <Metal/MTLRenderCommandEncoder.hpp>
#include <Metal/MTLSampler.hpp>

#include <algorithm>

namespace mbgl {
namespace mtl {

Texture2D::Texture2D(Context& context_)
    : context(context_) {}

Texture2D::~Texture2D() {
    destroyMetalTexture();
}

gfx::Texture2D& Texture2D::setSamplerConfiguration(const SamplerState& samplerState_) noexcept {
    if (samplerState.filter == samplerState_.filter && samplerState.wrapU == samplerState_.wrapU &&
        samplerState.wrapV == samplerState_.wrapV && samplerState.maxAnisotropy == samplerState_.maxAnisotropy &&
        samplerState.mipmapped == samplerState_.mipmapped) {
        return *this;
    }

    const bool mipmappedChanged = samplerState.mipmapped != samplerState_.mipmapped;
    samplerState = samplerState_;
    if (mipmappedChanged) {
        textureDirty = true;
    }
    samplerStateDirty = true;
    return *this;
}

gfx::Texture2D& Texture2D::setFormat(gfx::TexturePixelType pixelFormat_,
                                     gfx::TextureChannelDataType channelType_) noexcept {
    if (pixelFormat_ == pixelFormat && channelType_ == channelType) {
        return *this;
    }

    destroyMetalTexture();

    pixelFormat = pixelFormat_;
    channelType = channelType_;
    textureDirty = true;
    return *this;
}

gfx::Texture2D& Texture2D::setSize(mbgl::Size size_) noexcept {
    if (size_ == size) {
        return *this;
    }

    destroyMetalTexture();

    size = size_;
    textureDirty = true;
    return *this;
}

gfx::Texture2D& Texture2D::setImage(std::shared_ptr<PremultipliedImage> image_) noexcept {
    image = std::move(image_);
    return *this;
}

size_t Texture2D::getDataSize() const noexcept {
    const auto stride = getPixelStride(); // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
    if (!samplerState.mipmapped) {
        return static_cast<size_t>(size.width) * size.height * stride;
    }

    size_t total = 0;
    uint16_t width = size.width;
    uint16_t height = size.height;
    while (width > 0 && height > 0) {
        total += static_cast<size_t>(width) * height * stride;
        if (width == 1 && height == 1) {
            break;
        }
        width = std::max<uint16_t>(1, width / 2);
        height = std::max<uint16_t>(1, height / 2);
    }
    return total;
}

size_t Texture2D::getPixelStride() const noexcept {
    switch (channelType) {
        case gfx::TextureChannelDataType::UnsignedByte:
            return 1 * numChannels(); // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
        case gfx::TextureChannelDataType::HalfFloat:
            return 2 * numChannels(); // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
        case gfx::TextureChannelDataType::Float:
            return 4 * numChannels(); // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
        case gfx::TextureChannelDataType::UnsignedShort565:
            return 2; // packed 16-bit, channel count does not apply
    }
}

size_t Texture2D::numChannels() const noexcept {
    switch (pixelFormat) {
        case gfx::TexturePixelType::RGBA:
            return 4;
        case gfx::TexturePixelType::Alpha:
            return 1;
        case gfx::TexturePixelType::Stencil:
            return 1;
        case gfx::TexturePixelType::Depth:
            return 1;
        default:
            return 0;
    }
}

MTL::PixelFormat Texture2D::getMetalPixelFormat() const noexcept {
    // On iOS simulator and x86-64, we need to use the combined depth/stencil format.  If the depth and stencil
    // formats are both set on a render pipeline, they have to be identical or we'll get, e.g.:
    //     validateWithDevice:4343: failed assertion `Render Pipeline Descriptor Validation
    //                              depthAttachmentPixelFormat (MTLPixelFormatDepth32Float) and
    //                              stencilAttachmentPixelFormat (MTLPixelFormatStencil8) must match.

#if TARGET_OS_SIMULATOR || defined(__x86_64__)
    if ((channelType == gfx::TextureChannelDataType::Float ||
         channelType == gfx::TextureChannelDataType::UnsignedByte) &&
        (pixelFormat == gfx::TexturePixelType::Depth || pixelFormat == gfx::TexturePixelType::Stencil)) {
        return MTL::PixelFormatDepth32Float_Stencil8;
    }
#endif

    switch (channelType) {
        case gfx::TextureChannelDataType::UnsignedByte:
            switch (pixelFormat) {
                case gfx::TexturePixelType::RGBA:
                    return MTL::PixelFormat::PixelFormatRGBA8Unorm;
                case gfx::TexturePixelType::Alpha:
                    return MTL::PixelFormat::PixelFormatA8Unorm;
                case gfx::TexturePixelType::Stencil:
                    return MTL::PixelFormat::PixelFormatStencil8;
                default:
                    assert(false);
                    return MTL::PixelFormat::PixelFormatInvalid;
            }
        case gfx::TextureChannelDataType::HalfFloat:
            switch (pixelFormat) {
                case gfx::TexturePixelType::RGBA:
                    return MTL::PixelFormat::PixelFormatRGBA16Float;
                case gfx::TexturePixelType::Alpha:
                    return MTL::PixelFormat::PixelFormatR16Float;
                default:
                    assert(false);
                    return MTL::PixelFormat::PixelFormatInvalid;
            }
        case gfx::TextureChannelDataType::Float:
            switch (pixelFormat) {
                case gfx::TexturePixelType::RGBA:
                    return MTL::PixelFormat::PixelFormatRGBA32Float;
                case gfx::TexturePixelType::Alpha:
                    return MTL::PixelFormat::PixelFormatR32Float;
                case gfx::TexturePixelType::Depth:
                    return MTL::PixelFormat::PixelFormatDepth32Float;
                default:
                    assert(false);
                    return MTL::PixelFormat::PixelFormatInvalid;
            }
        case gfx::TextureChannelDataType::UnsignedShort565:
            switch (pixelFormat) {
                case gfx::TexturePixelType::RGBA:
#if TARGET_OS_SIMULATOR || defined(__x86_64__)
                    // Packed 16-bit colour formats are not available in the
                    // simulator's Metal environment — fall back to RGBA8
                    // (double the memory, identical rendering).
                    return MTL::PixelFormat::PixelFormatRGBA8Unorm;
#else
                    return MTL::PixelFormat::PixelFormatB5G6R5Unorm;
#endif
                default:
                    assert(false);
                    return MTL::PixelFormat::PixelFormatInvalid;
            }
        default:
            assert(false);
            return MTL::PixelFormat::PixelFormatInvalid;
    }
}

void Texture2D::createMetalTexture() {
    if (size == Size{0, 0}) {
        return;
    }

    destroyMetalTexture();

    const auto format = getMetalPixelFormat();
    if (format == MTL::PixelFormat::PixelFormatInvalid) {
        return;
    }

    // Create a new texture object
    if (auto textureDescriptor = NS::RetainPtr(MTL::TextureDescriptor::texture2DDescriptor(
            format, size.width, size.height, /*mipmapped=*/samplerState.mipmapped))) {
        textureDescriptor->setUsage(usage);
#if TARGET_OS_SIMULATOR || defined(__x86_64__)
        switch (format) {
            case MTL::PixelFormatDepth16Unorm:
            case MTL::PixelFormatDepth32Float:
            case MTL::PixelFormatStencil8:
            case MTL::PixelFormatDepth24Unorm_Stencil8:
            case MTL::PixelFormatDepth32Float_Stencil8:
            case MTL::PixelFormatX32_Stencil8:
            case MTL::PixelFormatX24_Stencil8:
                // On iOS simulator and x86-64, the default shared mode is invalid for depth and stencil textures.
                //  'Texture Descriptor Validation MTLTextureDescriptor: Depth, Stencil, DepthStencil
                //   textures cannot be allocated with MTLStorageModeShared on this device.
                textureDescriptor->setStorageMode(MTL::StorageMode::StorageModePrivate);
                break;
            default:
                break;
        }
#endif
        metalTexture = context.createMetalTexture(std::move(textureDescriptor));
        if (!metalTexture) {
            throw std::bad_alloc();
        }
    }

    if (metalTexture) {
        textureDirty = false;
        context.threadSafeAccessRenderingStats([&](gfx::RenderingStats& stats) {
            stats.numCreatedTextures++;
            stats.numActiveTextures++;
            stats.memTextures += getDataSize();
        });
    }
}

void Texture2D::create() {
    // Dynamic texture uploads call this from worker threads, while the render thread changes and replaces the sampler
    // state without a lock, so the sampler state is left to `bind`.
    if (textureDirty) {
        createMetalTexture();
    }
}

void Texture2D::destroyMetalTexture() noexcept {
    if (!metalTexture) {
        return;
    }

    metalTexture.reset();
    context.threadSafeAccessRenderingStats([&](gfx::RenderingStats& stats) {
        stats.numActiveTextures--;
        stats.memTextures -= getDataSize();
    });
}

gfx::Texture2D& Texture2D::setUsage(MTL::TextureUsage usage_) noexcept {
    usage = usage_;
    textureDirty = true;
    return *this;
}

MTL::Texture* Texture2D::getMetalTexture() const noexcept {
    assert(metalTexture);
    return metalTexture.get();
}

void Texture2D::updateSamplerConfiguration() {
    auto samplerDescriptor = NS::TransferPtr(MTL::SamplerDescriptor::alloc()->init());
    samplerDescriptor->setMinFilter(samplerState.filter == gfx::TextureFilterType::Nearest
                                        ? MTL::SamplerMinMagFilterNearest
                                        : MTL::SamplerMinMagFilterLinear);
    samplerDescriptor->setMagFilter(samplerState.filter == gfx::TextureFilterType::Nearest
                                        ? MTL::SamplerMinMagFilterNearest
                                        : MTL::SamplerMinMagFilterLinear);
    samplerDescriptor->setMipFilter(samplerState.mipmapped ? MTL::SamplerMipFilterLinear
                                                           : MTL::SamplerMipFilterNotMipmapped);
    samplerDescriptor->setMaxAnisotropy(std::max<NS::UInteger>(1, samplerState.maxAnisotropy));
    samplerDescriptor->setSAddressMode(samplerState.wrapU == gfx::TextureWrapType::Clamp
                                           ? MTL::SamplerAddressModeClampToEdge
                                           : MTL::SamplerAddressModeRepeat);
    samplerDescriptor->setTAddressMode(samplerState.wrapV == gfx::TextureWrapType::Clamp
                                           ? MTL::SamplerAddressModeClampToEdge
                                           : MTL::SamplerAddressModeRepeat);
    metalSamplerState = context.createMetalSamplerState(samplerDescriptor);
    if (!metalSamplerState) {
        throw std::bad_alloc();
    }

    samplerStateDirty = false;
}

void Texture2D::bind(RenderPass& renderPass, int32_t location) {
    assert(!textureDirty);

    // Update the sampler state if it was changed after resource creation
    if (samplerStateDirty) {
        updateSamplerConfiguration();
    }

    if (!metalTexture) {
        // Rate-limited: fires per bind, and a nil texture under memory
        // pressure would otherwise flood the log every frame.
        static std::atomic<int> nullBindLogCount{0};
        if (nullBindLogCount.fetch_add(1) < 3) {
            mbgl::Log::Error(mbgl::Event::Render, "Trying to bind null Metal texture!");
        }
        // KLATTRA diagnostics: a nil-bound sampler slot reads BLACK on Apple
        // GPUs, and the Log::Error above is swallowed by the simulator. Echo
        // to stderr with enough identity to correlate with visible flashes.
        static const bool trace = std::getenv("KLATTRA_TRACE_STDERR") != nullptr;
        if (trace) {
            static std::atomic<int> diagNullBudget{400};
            if (diagNullBudget.fetch_sub(1) > 0) {
                fprintf(stderr,
                        "[KLATTRA_TRACE] [KLATTRA TEXBIND] nil-bind name=%s size=%ux%u loc=%d dirty=%d frame=%llu\n",
                        diagGetName().empty() ? "-" : diagGetName().c_str(),
                        size.width,
                        size.height,
                        location,
                        textureDirty ? 1 : 0,
                        static_cast<unsigned long long>(context.diagFrameIndex()));
            }
        }
    }

    // KLATTRA diagnostics (2D black-flash hunt): a render-target colour
    // attachment sampled before its pass ever encoded reads UNDEFINED
    // memory (black), and one whose encode landed after this frame's flush
    // point commits at endFrame — after the main pass — so this frame reads
    // it one frame early. Both are exactly one-frame black flashes.
    if (diagIsRenderTargetColor()) {
        static const bool trace = [] {
            if (std::getenv("KLATTRA_TRACE_STDERR") != nullptr) return true;
            const char* v = std::getenv("KLATTRA_LOG_TEXBIND");
            return v && !(*v == '0' || *v == 'f' || *v == 'F');
        }();
        if (trace) {
            static std::atomic<int> diagBindLogBudget{200};
            if (!diagHasContentEncoded()) {
                if (diagBindLogBudget.fetch_sub(1) > 0) {
                    fprintf(stderr,
                            "[KLATTRA_TRACE] [KLATTRA TEXBIND] undefined-sample name=%s size=%ux%u frame=%llu\n",
                            diagGetName().c_str(),
                            size.width,
                            size.height,
                            static_cast<unsigned long long>(context.diagFrameIndex()));
                    // Device syslog too — undefined render-target samples draw
                    // as black tiles and the stderr line is simulator-only.
                    mbgl::Log::Warning(mbgl::Event::Render,
                                       "[KLATTRA TEXBIND] undefined-sample name=" + diagGetName() + " size=" +
                                           std::to_string(size.width) + "x" + std::to_string(size.height) +
                                           " frame=" + std::to_string(context.diagFrameIndex()));
                }
            } else if (diagGetEncodedLateFrame() == context.diagFrameIndex()) {
                if (diagBindLogBudget.fetch_sub(1) > 0) {
                    fprintf(stderr,
                            "[KLATTRA_TRACE] [KLATTRA TEXBIND] late-encode-sample name=%s size=%ux%u frame=%llu\n",
                            diagGetName().c_str(),
                            size.width,
                            size.height,
                            static_cast<unsigned long long>(context.diagFrameIndex()));
                }
            }
        }
    }

    // Bind to BOTH vertex and fragment stages to support vertex shader texture sampling (e.g., terrain DEM)
    renderPass.setVertexTexture(metalTexture, location);
    renderPass.setVertexSamplerState(metalSamplerState, location);
    renderPass.setFragmentTexture(metalTexture, location);
    renderPass.setFragmentSamplerState(metalSamplerState, location);

    context.threadSafeAccessRenderingStats([&](gfx::RenderingStats& stats) { stats.numTextureBindings++; });
}

void Texture2D::unbind(RenderPass&, int32_t /*location*/) noexcept {
    context.threadSafeAccessRenderingStats([&](gfx::RenderingStats& stats) { stats.numTextureBindings--; });
}

void Texture2D::upload(const void* pixelData, const Size& size_) {
    setSize(size_);
    if (textureDirty) {
        createMetalTexture();
    }
    if (samplerStateDirty) {
        updateSamplerConfiguration();
    }
    if (pixelData) {
        if (!metalTexture) {
            static std::atomic<int> nullUploadLogCount{0};
            if (nullUploadLogCount.fetch_add(1) < 3) {
                mbgl::Log::Error(mbgl::Event::Render, "No Metal texture to upload to!");
            }
        }
        uploadSubRegion(pixelData, size, 0, 0);
    }
}

void Texture2D::uploadSubRegion(const void* pixelData, const Size& size_, uint16_t xOffset, uint16_t yOffset) noexcept {
    assert(metalTexture.get());
    assert(!textureDirty);

    const MTL::Region region = MTL::Region::Make2D(xOffset, yOffset, size_.width, size_.height);
    const NS::UInteger bytesPerRow = size_.width * getPixelStride();
    metalTexture->replaceRegion(region, 0, pixelData, bytesPerRow);
    context.threadSafeAccessRenderingStats([&](gfx::RenderingStats& stats) {
        stats.numTextureUpdates++;
        stats.textureUpdateBytes += bytesPerRow * size_.height;
    });
}

void Texture2D::upload() {
    if (image && image->valid()) {
        setFormat(gfx::TexturePixelType::RGBA, gfx::TextureChannelDataType::UnsignedByte);
        upload(image->data.get(), image->size);
        image.reset();
    }
}

} // namespace mtl
} // namespace mbgl
