#include <mbgl/renderer/layers/render_hillshade_layer.hpp>

#include <algorithm>
#include <mbgl/renderer/buckets/hillshade_bucket.hpp>
#include <mbgl/renderer/render_tile.hpp>
#include <mbgl/renderer/sources/render_raster_dem_source.hpp>
#include <mbgl/renderer/paint_parameters.hpp>
#include <mbgl/renderer/render_static_data.hpp>
#include <mbgl/tile/tile.hpp>
#include <mbgl/style/layers/hillshade_layer_impl.hpp>
#include <mbgl/gfx/cull_face_mode.hpp>
#include <mbgl/gfx/offscreen_texture.hpp>
#include <mbgl/gfx/render_pass.hpp>
#include <mbgl/math/angles.hpp>
#include <mbgl/util/geo.hpp>

#include <mbgl/renderer/layers/hillshade_layer_tweaker.hpp>
#include <mbgl/renderer/layers/hillshade_prepare_layer_tweaker.hpp>
#include <mbgl/renderer/layer_group.hpp>
#include <mbgl/renderer/render_target.hpp>
#include <mbgl/renderer/render_terrain.hpp>
#include <mbgl/renderer/update_parameters.hpp>
#include <mbgl/shaders/shader_program_base.hpp>
#include <mbgl/shaders/hillshade_layer_ubo.hpp>
#include <mbgl/gfx/drawable_builder.hpp>
#include <mbgl/gfx/drawable_impl.hpp>
#include <mbgl/gfx/hillshade_prepare_drawable_data.hpp>

#include <cstring>
#include <mbgl/gfx/shader_group.hpp>
#include <mbgl/gfx/shader_registry.hpp>

#include <cstdlib>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace mbgl {

using namespace style;
using namespace shaders;

namespace {

inline const HillshadeLayer::Impl& impl_cast(const Immutable<style::Layer::Impl>& impl) {
    assert(impl->getTypeInfo() == HillshadeLayer::Impl::staticTypeInfo());
    return static_cast<const HillshadeLayer::Impl&>(*impl);
}

bool klattraLogDrapeStale() {
    static const bool enabled = std::getenv("KLATTRA_LOG_DRAPE_STALE") != nullptr;
    return enabled;
}

bool klattraDisableHillshadeDrape() {
#if MLN_RENDER_BACKEND_OPENGL
    // The final terrain pass already applies relief shading. Baking the
    // hillshade layer into the Android/OpenGL drape shades Topo a second time.
    // Keep an opt-in escape hatch while this backend-specific fix is verified.
    static const bool disabled = std::getenv("KLATTRA_ENABLE_HILLSHADE_DRAPE") == nullptr;
#else
    static const bool disabled = std::getenv("KLATTRA_DISABLE_HILLSHADE_DRAPE") != nullptr;
#endif
    return disabled;
}

bool klattraHillshadeDrapeSameZoomOnly() {
    static const bool enabled = std::getenv("KLATTRA_HILLSHADE_DRAPE_SAME_ZOOM") != nullptr;
    return enabled;
}

bool klattraSingleHillshadeDrapeWriter() {
    static const bool enabled = std::getenv("KLATTRA_DISABLE_HILLSHADE_SINGLE_WRITER") == nullptr;
    return enabled;
}

bool klattraDisableBakeCarry() {
    static const bool disabled = std::getenv("KLATTRA_DISABLE_BAKE_CARRY") != nullptr;
    return disabled;
}

bool klattraHillshadeTileCoversTarget(const OverscaledTileID& sourceID,
                                      const OverscaledTileID& drapeID) {
    return sourceID.wrap == drapeID.wrap &&
           sourceID.canonical.z <= drapeID.canonical.z &&
           LayerTweaker::tilesOverlap(sourceID, drapeID);
}

bool klattraPreferHillshadeTile(const OverscaledTileID& candidate,
                                const OverscaledTileID& current,
                                const OverscaledTileID& drapeID) {
    // Both candidates cover the complete drape target. Prefer the closest
    // canonical source zoom, then the overscaled identity closest to the
    // target. The final stable-ID tie break prevents camera-order churn.
    if (candidate.canonical.z != current.canonical.z) {
        return candidate.canonical.z > current.canonical.z;
    }
    const auto candidateDelta = candidate.overscaledZ > drapeID.overscaledZ
                                    ? candidate.overscaledZ - drapeID.overscaledZ
                                    : drapeID.overscaledZ - candidate.overscaledZ;
    const auto currentDelta = current.overscaledZ > drapeID.overscaledZ
                                  ? current.overscaledZ - drapeID.overscaledZ
                                  : drapeID.overscaledZ - current.overscaledZ;
    if (candidateDelta != currentDelta) {
        return candidateDelta < currentDelta;
    }
    return candidate < current;
}

std::string klattraDrapeIDString(const OverscaledTileID& id) {
    return "z" + std::to_string(static_cast<int>(id.canonical.z)) + "/" +
           std::to_string(id.canonical.x) + "/" + std::to_string(id.canonical.y);
}

} // namespace

RenderHillshadeLayer::RenderHillshadeLayer(Immutable<style::HillshadeLayer::Impl> _impl)
    : RenderLayer(makeMutable<HillshadeLayerProperties>(std::move(_impl))),
      unevaluated(impl_cast(baseImpl).paint.untransitioned()) {
    styleDependencies = unevaluated.getDependencies();
}

RenderHillshadeLayer::~RenderHillshadeLayer() = default;

std::array<float, 2> RenderHillshadeLayer::getLatRange(const UnwrappedTileID& id) {
    const LatLng latlng0 = LatLng(id);
    const LatLng latlng1 = LatLng(UnwrappedTileID(id.canonical.z, id.canonical.x, id.canonical.y + 1));
    return {{static_cast<float>(latlng0.latitude()), static_cast<float>(latlng1.latitude())}};
}

// Keep old function for backward compatibility during transition
std::array<float, 2> RenderHillshadeLayer::getLight(const PaintParameters& parameters) {
    const auto& evaluated = static_cast<const HillshadeLayerProperties&>(*evaluatedProperties).evaluated;

    // Get first element from vectors (for backward compatibility)
    std::vector<float> directions = evaluated.get<HillshadeIlluminationDirection>();
    float azimuthal = util::deg2radf(directions.empty() ? 335.0f : directions[0]);

    if (evaluated.get<HillshadeIlluminationAnchor>() == HillshadeIlluminationAnchorType::Viewport)
        azimuthal = azimuthal - static_cast<float>(parameters.state.getBearing());
    return {{evaluated.get<HillshadeExaggeration>(), azimuthal}};
}

void RenderHillshadeLayer::transition(const TransitionParameters& parameters) {
    unevaluated = impl_cast(baseImpl).paint.transitioned(parameters, std::move(unevaluated));
    styleDependencies = unevaluated.getDependencies();
}

void RenderHillshadeLayer::layerChanged(const TransitionParameters& parameters,
                                        const Immutable<style::Layer::Impl>& impl,
                                        UniqueChangeRequestVec& changes) {
    RenderLayer::layerChanged(parameters, impl, changes);
    prepareLayerTweaker.reset();
}

void RenderHillshadeLayer::evaluate(const PropertyEvaluationParameters& parameters) {
    const auto previousProperties = staticImmutableCast<HillshadeLayerProperties>(evaluatedProperties);
    auto properties = makeMutable<HillshadeLayerProperties>(
        staticImmutableCast<HillshadeLayer::Impl>(baseImpl),
        unevaluated.evaluate(parameters, previousProperties->evaluated));

    passes = (properties->evaluated.get<style::HillshadeExaggeration>() > 0)
                 ? (RenderPass::Translucent | RenderPass::Pass3D)
                 : RenderPass::None;
    properties->renderPasses = mbgl::underlying_type(passes);
    evaluatedProperties = std::move(properties);
    if (layerTweaker) {
        layerTweaker->updateProperties(evaluatedProperties);
    }
    if (prepareLayerTweaker) {
        prepareLayerTweaker->updateProperties(evaluatedProperties);
    }
    // Mirror to per-drape-target tweakers — same pattern as
    // RenderRasterLayer / RenderFillLayer / RenderLineLayer.
    for (auto& [_, tw] : drapeLayerTweakers) {
        if (tw) tw->updateProperties(evaluatedProperties);
    }
}

bool RenderHillshadeLayer::hasTransition() const {
    return unevaluated.hasTransition();
}

bool RenderHillshadeLayer::hasCrossfade() const {
    return false;
}

void RenderHillshadeLayer::prepare(const LayerPrepareParameters& params) {
    renderTiles = params.source->getRenderTiles();
    maxzoom = params.source->getMaxZoom();

    updateRenderTileIDs();
}

namespace {
void activateRenderTarget(const RenderTargetPtr& renderTarget_, bool activate, UniqueChangeRequestVec& changes) {
    if (renderTarget_) {
        if (activate) {
            // The RenderTree has determined this render target should be included in the renderable set for a frame.
            // atFront ensures the hillshade prepare pass runs before any drape RenderTargets that sample its output.
            changes.emplace_back(std::make_unique<AddRenderTargetRequest>(renderTarget_, /*atFront=*/true));
        } else {
            // The RenderTree is informing us we should not render anything
            changes.emplace_back(std::make_unique<RemoveRenderTargetRequest>(renderTarget_));
        }
    }
}
} // namespace

void RenderHillshadeLayer::markLayerRenderable(bool willRender, UniqueChangeRequestVec& changes) {
    RenderLayer::markLayerRenderable(willRender, changes);
    removeRenderTargets(changes);
}

void RenderHillshadeLayer::layerRemoved(UniqueChangeRequestVec& changes) {
    RenderLayer::layerRemoved(changes);
    removeRenderTargets(changes);
}

void RenderHillshadeLayer::addRenderTarget(const RenderTargetPtr& renderTarget, UniqueChangeRequestVec& changes) {
    activateRenderTarget(renderTarget, true, changes);
    activatedRenderTargets.emplace_back(renderTarget);
}

void RenderHillshadeLayer::removeRenderTargets(UniqueChangeRequestVec& changes) {
    for (const auto& renderTarget : activatedRenderTargets) {
        activateRenderTarget(renderTarget, false, changes);
    }
    activatedRenderTargets.clear();
}

static const std::string HillshadePrepareShaderGroupName = "HillshadePrepareShader";
static const std::string HillshadeShaderGroupName = "HillshadeShader";

void RenderHillshadeLayer::update(gfx::ShaderRegistry& shaders,
                                  gfx::Context& context,
                                  [[maybe_unused]] const TransformState& state,
                                  const std::shared_ptr<UpdateParameters>&,
                                  [[maybe_unused]] const RenderTree& renderTree,
                                  UniqueChangeRequestVec& changes) {
    // Prepare targets are one-shot: each renders its DEM→hillshade pass once,
    // and afterwards only the bucket's texture reference matters. Retire them
    // from the orchestrator's render list as soon as that pass has run.
    // Previously they were removed ONLY on renderability transitions, which
    // (a) leaked every target once the per-frame renderability churn was
    // fixed (traska.26 hoist; 1,066 live targets with textures = the 3.3 GB
    // per-process-limit jetsam on pinch-hold, 2026-07-10), and (b) could
    // remove a target BEFORE its first render when a transition raced the
    // prepare — an undefined texture that draws as black tiles.
    activatedRenderTargets.erase(std::remove_if(activatedRenderTargets.begin(),
                                                activatedRenderTargets.end(),
                                                [&](const RenderTargetPtr& target) {
                                                    if (target && target->hasCompletedRender()) {
                                                        activateRenderTarget(target, false, changes);
                                                        target->removeLayerGroup(0);
                                                        return true;
                                                    }
                                                    return false;
                                                }),
                                 activatedRenderTargets.end());

    if (!renderTiles || renderTiles->empty()) {
        carriedBakeTextures.clear();
        removeAllDrawables();
        return;
    }

    // Set up a layer group
    if (!layerGroup) {
        if (auto layerGroup_ = context.createTileLayerGroup(layerIndex, /*initialCapacity=*/64, getID())) {
            setLayerGroup(std::move(layerGroup_), changes);
        } else {
            return;
        }
    }

    auto* tileLayerGroup = static_cast<TileLayerGroup*>(layerGroup.get());

    if (!layerTweaker) {
        layerTweaker = std::make_shared<HillshadeLayerTweaker>(getID(), evaluatedProperties);
        layerGroup->addLayerTweaker(layerTweaker);
    }

    if (!hillshadePrepareShader) {
        hillshadePrepareShader = context.getGenericShader(shaders, HillshadePrepareShaderGroupName);
    }

    if (!hillshadeShader) {
        hillshadeShader = context.getGenericShader(shaders, HillshadeShaderGroupName);
    }

    if (!hillshadePrepareShader || !hillshadeShader) {
        removeAllDrawables();
        return;
    }

    auto renderPass = RenderPass::Translucent;
    if (!(mbgl::underlying_type(renderPass) & evaluatedProperties->renderPasses)) {
        return;
    }

    stats.drawablesRemoved += tileLayerGroup->removeDrawablesIf(
        [&](gfx::Drawable& drawable) { return drawable.getTileID() && !hasRenderTile(*drawable.getTileID()); });

    // Drop carried bakes for tiles that left the cover.
    for (auto it = carriedBakeTextures.begin(); it != carriedBakeTextures.end();) {
        if (!hasRenderTile(it->first)) {
            it = carriedBakeTextures.erase(it);
        } else {
            ++it;
        }
    }

    // When terrain is active, drop main-pass hillshade drawables for tiles
    // with DEM coverage — they would render at z=0 and bleed past the
    // terrain mesh edges. The drape variants below paint hillshade onto
    // the mesh for those tiles. Tiles without DEM coverage keep their
    // main-pass drawables so hillshade doesn't vanish at zooms below the
    // DEM range. See `render_fill_layer.cpp` for the matching rationale.
    if (activeTerrain) {
        stats.drawablesRemoved += tileLayerGroup->removeDrawablesIf([&](gfx::Drawable& drawable) {
            const auto& tileID = drawable.getTileID();
            return tileID && activeTerrain->hasElevationCoverage(*tileID);
        });
    }

    // Mirror the cover-set cleanup for drape groups and prune stale drape
    // tweakers — same pattern as RenderRasterLayer / RenderFillLayer /
    // RenderLineLayer.
    if (activeTerrain) {
        std::unordered_set<OverscaledTileID> liveDrapeIDs;
        activeTerrain->visitDrapeTargets(
            [&](const OverscaledTileID& drapeID, TerrainDrapeTargetPtr& drapeTarget) {
                if (!drapeTarget) return;
                liveDrapeIDs.insert(drapeID);
                if (auto* drapeGroup = static_cast<TileLayerGroup*>(
                        drapeTarget->getLayerGroup(layerIndex).get())) {
                    std::size_t removedNotInCover = 0;
                    std::size_t removedNoOverlap = 0;
                    const auto removed = drapeGroup->removeDrawablesIf(
                        [&](gfx::Drawable& drawable) {
                            if (klattraDisableHillshadeDrape()) return true;
                            const auto& dID = drawable.getTileID();
                            if (!dID) return false;
                            if (!hasRenderTile(*dID)) {
                                // A terrain target can remain live while the
                                // RasterDEM source cover changes. In the
                                // single-writer path, keep its one completed
                                // full-cover hillshade until a prepared
                                // replacement is selected below. This carries
                                // continuity across tile-ID changes as well as
                                // same-tile bucket replacement.
                                if (klattraSingleHillshadeDrapeWriter() &&
                                    klattraHillshadeTileCoversTarget(*dID, drapeID)) {
                                    return false;
                                }
                                removedNotInCover++;
                                return true;
                            }
                            if (dID->wrap != drapeID.wrap ||
                                !LayerTweaker::tilesOverlap(*dID, drapeID)) {
                                removedNoOverlap++;
                                return true;
                            }
                            return false;
                        });
                    stats.drawablesRemoved += removed;
                    if (removed && klattraLogDrapeStale()) {
                        Log::Info(Event::Render,
                                  "[Klättra DRAPE_STALE] layer=" + getID() +
                                      " kind=hillshade drape=" + klattraDrapeIDString(drapeID) +
                                      " removed=" + std::to_string(removed) +
                                      " not-in-cover=" + std::to_string(removedNotInCover) +
                                      " no-overlap=" + std::to_string(removedNoOverlap));
                    }
                }
            });
        for (auto it = drapeLayerTweakers.begin(); it != drapeLayerTweakers.end();) {
            if (liveDrapeIDs.find(it->first) == liveDrapeIDs.end()) {
                it = drapeLayerTweakers.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (!staticDataSharedVertices) {
        staticDataSharedVertices = std::make_shared<HillshadeVertexVector>(RenderStaticData::rasterVertices());
    }
    if (!staticDataSharedIndices) {
        staticDataSharedIndices = std::make_shared<gfx::IndexVector<gfx::Triangles>>(
            RenderStaticData::quadTriangleIndices());
    }
    const auto staticDataSegments = RenderStaticData::rasterSegments();

    std::unique_ptr<gfx::DrawableBuilder> hillshadeBuilder;
    std::unique_ptr<gfx::DrawableBuilder> hillshadePrepareBuilder;

    gfx::VertexAttributeArrayPtr hillshadePrepareVertexAttrs;
    const auto getPrepareVertexAttributes = [&] {
        if (!hillshadePrepareVertexAttrs) {
            hillshadePrepareVertexAttrs = context.createVertexAttributeArray();

            if (const auto& attr = hillshadePrepareVertexAttrs->set(idHillshadePosVertexAttribute)) {
                attr->setSharedRawData(staticDataSharedVertices,
                                       offsetof(HillshadeLayoutVertex, a1),
                                       0,
                                       sizeof(HillshadeLayoutVertex),
                                       gfx::AttributeDataType::Short2);
            }
            if (const auto& attr = hillshadePrepareVertexAttrs->set(idHillshadeTexturePosVertexAttribute)) {
                attr->setSharedRawData(staticDataSharedVertices,
                                       offsetof(HillshadeLayoutVertex, a2),
                                       0,
                                       sizeof(HillshadeLayoutVertex),
                                       gfx::AttributeDataType::Short2);
            }
        }
        return hillshadePrepareVertexAttrs;
    };

    // Flat-neutral prepared texture: RG=128 decodes to deriv=0 in the
    // hillshade shader, so a tile whose prepare target has not baked yet
    // shades exactly like flat terrain — instead of sampling undefined
    // (black) memory (the launch/churn black flash) or blinking off
    // entirely (the .42 enable-gate).
    if (!neutralPrepareTexture) {
        auto img = std::make_shared<PremultipliedImage>(Size{2, 2});
        constexpr uint8_t flatPixel[4] = {128, 128, 0, 255};
        for (std::size_t i = 0; i + 3 < img->bytes(); i += 4) {
            std::memcpy(img->data.get() + i, flatPixel, 4);
        }
        neutralPrepareTexture = context.createTexture2D();
        if (neutralPrepareTexture) {
            neutralPrepareTexture->setImage(std::move(img));
        }
    }

    // The RasterDEM continuity cover can legitimately contain parent,
    // child, and multiple overscaled identities at once. Routing every one
    // into a terrain target alpha-composites hillshade repeatedly: the device
    // trace captured 42 writers normally and 86 even under a same-zoom
    // control. Those repeated translucent passes wash the official green and
    // yellow land-cover colours toward the hillshade palette while later
    // roads and contours remain crisp.
    //
    // Select one source tile that covers each entire drape target. The exact
    // tile wins, otherwise the nearest loaded ancestor supplies continuous
    // relief. Partial child tiles are deliberately excluded: accepting them
    // would require a disjoint stencil cover to preserve the one-writer-per-
    // pixel invariant.
    std::unordered_map<OverscaledTileID, OverscaledTileID> selectedHillshadeTiles;
    if (activeTerrain && !klattraDisableHillshadeDrape() && klattraSingleHillshadeDrapeWriter()) {
        activeTerrain->visitDrapeTargets(
            [&](const OverscaledTileID& drapeID, TerrainDrapeTargetPtr& drapeTarget) {
                if (!drapeTarget) return;

                std::optional<OverscaledTileID> selected;
                for (const RenderTile& candidateTile : *renderTiles) {
                    const auto& candidateID = candidateTile.getOverscaledTileID();
                    if (!klattraHillshadeTileCoversTarget(candidateID, drapeID)) {
                        continue;
                    }
                    auto* candidateBucket = candidateTile.getBucket(*baseImpl);
                    if (!candidateBucket || !candidateBucket->hasData()) {
                        continue;
                    }
                    if (!selected || klattraPreferHillshadeTile(candidateID, *selected, drapeID)) {
                        selected = candidateID;
                    }
                }
                if (selected) {
                    selectedHillshadeTiles.emplace(drapeID, *selected);
                }
            });
    }

    for (const RenderTile& tile : *renderTiles) {
        const auto& tileID = tile.getOverscaledTileID();

        auto* bucket_ = tile.getBucket(*baseImpl);
        if (!bucket_ || !bucket_->hasData()) {
            removeTile(renderPass, tileID);
            continue;
        }

        auto& bucket = static_cast<HillshadeBucket&>(*bucket_);

#if defined(__ANDROID__) && MLN_RENDER_BACKEND_OPENGL
        if (activeTerrain && klattraDisableHillshadeDrape() && activeTerrain->hasElevationCoverage(tileID)) {
            // Neither pass consumes prepared hillshade here: terrain supplies
            // its own relief shading and suppresses flat hillshade. Coverage
            // may have arrived after preparation, so retire existing output
            // as well as avoiding new allocation. Keep the shared raw DEM for
            // terrain displacement and CPU elevation queries.
            removeTile(renderPass, tileID);
            carriedBakeTextures.erase(tileID);
            if (bucket.renderTarget) {
                const auto target = bucket.renderTarget;
                activatedRenderTargets.erase(
                    std::remove_if(activatedRenderTargets.begin(), activatedRenderTargets.end(),
                                   [&](const RenderTargetPtr& activated) {
                                       if (activated != target) return false;
                                       activateRenderTarget(activated, false, changes);
                                       return true;
                                   }),
                    activatedRenderTargets.end());
                bucket.renderTarget.reset();
            }
            bucket.renderTargetPrepared = false;
            continue;
        }
#endif

        const auto prevBucketID = getRenderTileBucketID(tileID);
        if (prevBucketID != util::SimpleIdentity::Empty && prevBucketID != bucket.getID()) {
            // This tile was previously set up from a different bucket, drop and re-create any drawables for it.
            removeTile(renderPass, tileID);
            // Also drop drape-pass drawables for this tile (see
            // render_fill_layer.cpp comment).
            if (activeTerrain) {
                activeTerrain->visitDrapeTargets(
                    [&](const OverscaledTileID&, TerrainDrapeTargetPtr& drapeTarget) {
                        if (!drapeTarget) return;
                        if (auto* drapeGroup = static_cast<TileLayerGroup*>(
                                drapeTarget->getLayerGroup(layerIndex).get())) {
                            stats.drawablesRemoved += drapeGroup->removeDrawables(renderPass, tileID).size();
                        }
                    });
            }
        }
        setRenderTileBucketID(tileID, bucket.getID());

        // Carry the completed bake for this tile. On a re-parse frame the
        // fresh bucket's target is unbaked, so the entry still holds the
        // previous bucket's bake until the replacement completes and
        // overwrites it here.
        if (!klattraDisableBakeCarry() && bucket.renderTarget && bucket.renderTarget->hasCompletedRender()) {
            carriedBakeTextures[tileID] = bucket.renderTarget->getTexture();
        }

        if (!bucket.renderTargetPrepared) {
            auto texture = bucket.getOrCreateDEMTexture(context);
            if (!texture) {
                continue;
            }

            // Set up tile render target
            const uint16_t tilesize = bucket.getDEMData().dim;
            auto renderTarget = context.createRenderTarget({tilesize, tilesize},
                                                           gfx::TextureChannelDataType::UnsignedByte);
            if (!renderTarget) {
                continue;
            }
            renderTarget->setDebugName("hillshade-prep " + klattraDrapeIDString(tileID));
            bucket.renderTarget = renderTarget;
            bucket.renderTargetPrepared = true;
            addRenderTarget(renderTarget, changes);

            // Force the offscreen colour texture to allocate its underlying GPU
            // texture immediately. Without this the drape pass (which renders
            // before the prepare pass on the very first frame the bucket is
            // alive) would try to bind a `textureDirty == true` Texture2D and
            // hit `assert(!textureDirty)` in mtl::Texture2D::bind. The texture
            // contents are undefined until the prepare pass runs once, but
            // sampling an empty colour buffer is recoverable; sampling an
            // unallocated one is a crash.
            if (const auto& tex = renderTarget->getTexture()) {
                tex->create();
            }

            auto singleTileLayerGroup = context.createTileLayerGroup(0, /*initialCapacity=*/1, getID());
            if (!singleTileLayerGroup) {
                return;
            }
            renderTarget->addLayerGroup(singleTileLayerGroup, /*replace=*/true);

            if (!prepareLayerTweaker) {
                prepareLayerTweaker = std::make_shared<HillshadePrepareLayerTweaker>(getID(), evaluatedProperties);
            }
            singleTileLayerGroup->addLayerTweaker(prepareLayerTweaker);

            hillshadePrepareBuilder = context.createDrawableBuilder("hillshadePrepare");
            hillshadePrepareBuilder->setShader(hillshadePrepareShader);
            hillshadePrepareBuilder->setDepthType(gfx::DepthMaskType::ReadOnly);
            hillshadePrepareBuilder->setColorMode(gfx::ColorMode::unblended());
            hillshadePrepareBuilder->setCullFaceMode(gfx::CullFaceMode::disabled());
            hillshadePrepareBuilder->setRenderPass(renderPass);
            hillshadePrepareBuilder->setVertexAttributes(getPrepareVertexAttributes());
            hillshadePrepareBuilder->setRawVertices(
                {}, staticDataSharedVertices->elements(), gfx::AttributeDataType::Short2);
            hillshadePrepareBuilder->setSegments(gfx::Triangles(),
                                                 staticDataSharedIndices->vector(),
                                                 staticDataSegments.data(),
                                                 staticDataSegments.size());

            hillshadePrepareBuilder->setTexture(texture, idHillshadeImageTexture);

            hillshadePrepareBuilder->flush(context);

            for (auto& drawable : hillshadePrepareBuilder->clearDrawables()) {
                drawable->setTileID(tileID);
                drawable->setLayerTweaker(prepareLayerTweaker);
                drawable->setData(std::make_unique<gfx::HillshadePrepareDrawableData>(
                    bucket.getDEMData().stride, bucket.getDEMData().encoding, maxzoom));
                singleTileLayerGroup->addDrawable(renderPass, tileID, std::move(drawable));
                ++stats.drawablesAdded;
            }
        }

        // While this tile's target bakes (fresh tile, or a bucket re-parse
        // that recreated it), sample the carried previous bake if there is
        // one, else the flat-neutral texture.
        gfx::Texture2DPtr unbakedFallback = neutralPrepareTexture;
        if (!klattraDisableBakeCarry()) {
            if (const auto carried = carriedBakeTextures.find(tileID);
                carried != carriedBakeTextures.end() && carried->second) {
                unbakedFallback = carried->second;
            }
        }

        // Set up tile drawable
        std::shared_ptr<HillshadeVertexVector> vertices;
        std::shared_ptr<gfx::IndexVector<gfx::Triangles>> indices;
        auto* segments = &staticDataSegments;

        if (!bucket.vertices.empty() && !bucket.indices.empty() && !bucket.segments.empty()) {
            vertices = bucket.sharedVertices;
            indices = bucket.sharedIndices;
            segments = &bucket.segments;
        } else {
            vertices = staticDataSharedVertices;
            indices = staticDataSharedIndices;
        }

        if (!hillshadeBuilder) {
            hillshadeBuilder = context.createDrawableBuilder("hillshade");
        }

        gfx::VertexAttributeArrayPtr hillshadeVertexAttrs;
        auto buildVertexAttributes = [&] {
            if (!hillshadeVertexAttrs) {
                hillshadeVertexAttrs = context.createVertexAttributeArray();

                if (const auto& attr = hillshadeVertexAttrs->set(idHillshadePosVertexAttribute)) {
                    attr->setSharedRawData(vertices,
                                           offsetof(HillshadeLayoutVertex, a1),
                                           0,
                                           sizeof(HillshadeLayoutVertex),
                                           gfx::AttributeDataType::Short2);
                }
                if (const auto& attr = hillshadeVertexAttrs->set(idHillshadeTexturePosVertexAttribute)) {
                    attr->setSharedRawData(vertices,
                                           offsetof(HillshadeLayoutVertex, a2),
                                           0,
                                           sizeof(HillshadeLayoutVertex),
                                           gfx::AttributeDataType::Short2);
                }
            }
            return hillshadeVertexAttrs;
        };

        // Phase 2 drape routing: emit a copy of this hillshade tile's prepared
        // colour quad into each overlapping DEM drape RenderTarget so the
        // terrain mesh can sample hillshade as it displaces. A bucket re-parse
        // replaces its prepare target before the new bake completes. The 2D
        // path below already keeps the previous completed bake bound during
        // that window; terrain drape used to remove the old drawable and skip
        // routing altogether, producing a one-frame hillshade-off/on light
        // jump. Route the same carried (or flat-neutral) fallback immediately,
        // then update the existing drawable's texture when the fresh bake is
        // ready. Done before updateTile because its lambda may move indices.
        const bool currentBakePrepared = bucket.renderTarget && bucket.renderTarget->hasCompletedRender();
        const gfx::Texture2DPtr drapeBakeTexture = currentBakePrepared
                                                       ? bucket.renderTarget->getTexture()
                                                       : unbakedFallback;
        if (activeTerrain && !currentBakePrepared && drapeBakeTexture && klattraLogDrapeStale()) {
            Log::Info(Event::Render,
                      "[Klättra DRAPE_STALE] layer=" + getID() +
                          " kind=hillshade-drape-bake-carry tile=" + klattraDrapeIDString(tileID) +
                          " fallback=" +
                              std::string(drapeBakeTexture == neutralPrepareTexture ? "neutral" : "carried") +
                          " action=route-fallback");
        }
        if (activeTerrain && klattraDisableHillshadeDrape()) {
            if (klattraLogDrapeStale()) {
                Log::Info(Event::Render,
                          "[Klättra DRAPE_STALE] layer=" + getID() +
                              " kind=hillshade-drape-disabled tile=" + klattraDrapeIDString(tileID));
            }
        } else if (activeTerrain && drapeBakeTexture) {
            activeTerrain->visitDrapeTargets(
                [&](const OverscaledTileID& drapeID, TerrainDrapeTargetPtr& drapeTarget) {
                    if (!drapeTarget || !LayerTweaker::tilesOverlap(tileID, drapeID)) return;
                    if (klattraSingleHillshadeDrapeWriter()) {
                        const auto selected = selectedHillshadeTiles.find(drapeID);
                        if (selected == selectedHillshadeTiles.end() || selected->second != tileID) {
                            return;
                        }
                    }
                    if (klattraHillshadeDrapeSameZoomOnly() && tileID.canonical.z != drapeID.canonical.z) {
                        if (klattraLogDrapeStale()) {
                            Log::Info(Event::Render,
                                      "[Klättra DRAPE_STALE] layer=" + getID() +
                                          " kind=hillshade-crosszoom-skip tile=" + klattraDrapeIDString(tileID) +
                                          " drape=" + klattraDrapeIDString(drapeID));
                        }
                        return;
                    }

                    auto& tw = drapeLayerTweakers[drapeID];
                    if (!tw) {
                        tw = std::make_shared<HillshadeLayerTweaker>(
                            getID() + "-drape", evaluatedProperties, drapeID);
                    }

                    auto* drapeGroup = static_cast<TileLayerGroup*>(
                        drapeTarget->getLayerGroup(layerIndex).get());
                    if (!drapeGroup) {
                        auto newGroup = context.createTileLayerGroup(
                            layerIndex, /*initialCapacity=*/4, getID() + "-drape");
                        if (!newGroup) return;
                        newGroup->addLayerTweaker(tw);
                        drapeTarget->addLayerGroup(newGroup, /*replace=*/false);
                        drapeGroup = newGroup.get();
                    }

                    // The group survives prepare-target replacement. Refresh
                    // its binding every frame so the carried texture swaps to
                    // the completed bake atomically instead of leaving a stale
                    // texture or opening a contentless drape frame.
                    const auto refreshed = drapeGroup->visitDrawables(renderPass, tileID, [&](gfx::Drawable& drawable) {
                            drawable.setTexture(drapeBakeTexture, idHillshadeImageTexture);
                        });
                    if (refreshed > 0) {
                        if (klattraSingleHillshadeDrapeWriter()) {
                            stats.drawablesRemoved += drapeGroup->removeDrawablesIf([&](gfx::Drawable& drawable) {
                                const auto& drawableID = drawable.getTileID();
                                return drawableID && *drawableID != tileID;
                            });
                        }
                        return;
                    }

                    if (klattraSingleHillshadeDrapeWriter() && !drapeGroup->empty()) {
                        if (drapeBakeTexture == neutralPrepareTexture) {
                            // Do not replace a completed cross-tile bake with
                            // the flat-neutral startup texture. The selected
                            // tile will atomically take over when its prepared
                            // or carried bake is available.
                            return;
                        }
                        stats.drawablesRemoved +=
                            drapeGroup->removeDrawablesIf([](gfx::Drawable&) { return true; });
                    }

                    auto drapeBuilder = context.createDrawableBuilder("hillshade-drape");
                    if (!drapeBuilder) return;
                    drapeBuilder->setShader(hillshadeShader);
                    drapeBuilder->setDepthType(gfx::DepthMaskType::ReadOnly);
                    drapeBuilder->setColorMode(gfx::ColorMode::alphaBlended());
                    drapeBuilder->setCullFaceMode(gfx::CullFaceMode::disabled());
                    drapeBuilder->setRenderPass(renderPass);
                    drapeBuilder->setVertexAttributes(buildVertexAttributes());
                    drapeBuilder->setRawVertices({}, vertices->elements(), gfx::AttributeDataType::Short2);
                    drapeBuilder->setSegments(
                        gfx::Triangles(), indices->vector(), segments->data(), segments->size());
                    drapeBuilder->setTexture(drapeBakeTexture, idHillshadeImageTexture);
                    drapeBuilder->flush(context);

                    for (auto& drapeDrawable : drapeBuilder->clearDrawables()) {
                        drapeDrawable->setTileID(tileID);
                        drapeDrawable->setLayerTweaker(tw);
                        drapeGroup->addDrawable(renderPass, tileID, std::move(drapeDrawable));
                        ++stats.drawablesAdded;
                    }
                    if (klattraSingleHillshadeDrapeWriter()) {
                        static bool loggedSingleWriterIdentity = false;
                        if (!loggedSingleWriterIdentity) {
                            Log::Info(Event::Render,
                                      "[Klättra DRAPE_STALE] kind=hillshade-drape-single-writer "
                                      "action=replace-overlap");
                            loggedSingleWriterIdentity = true;
                        }
                    }
                });
        }

        // When terrain is active and this tile has DEM coverage, hillshade
        // is consumed exclusively via the drape RenderTarget — emitting
        // the main 2D tile drawable as well would render hillshade as a
        // flat translucent overlay on top of the extruded terrain mesh
        // (terrain renders LAST in the opaque pass, but hillshade is
        // translucent and renders after that), hiding the 3D effect. Skip
        // the main drawable in that case; the drape drawable above already
        // routed the prepared colour into the per-DEM-tile drape target.
        //
        // When this tile has no DEM coverage, fall through to the main-pass
        // emit so hillshade still renders flat.
        if (activeTerrain && activeTerrain->hasElevationCoverage(tileID)) {
            removeTile(renderPass, tileID);
            continue;
        }

        // A tile every child covers gets an empty mask: HillshadeBucket::setMask then
        // leaves one empty segment and no vertices, which means "draw nothing". The
        // vertex check below took that for "no mask" and drew the full-tile quad, so a
        // fully covered parent (cover-hold keeps them after a camera flight, and an idle
        // map never ages them out) shaded its whole area again over its children: a
        // darker, blurrier block ending at the parent's tile edge (Traska Android QA
        // 2026-10-13, 6:33,22 over 7:66-67,44-45, seam at 11.25 E).
        if (bucket.mask.empty()) {
            removeTile(renderPass, tileID);
            continue;
        }

        const auto updateExisting = [&](gfx::Drawable& drawable) {
            // Only current drawables are updated, ones produced for
            // a previous style retain the attribute values for that style.
            if (drawable.getLayerTweaker() != layerTweaker) {
                return false;
            }

            drawable.updateVertexAttributes(buildVertexAttributes(),
                                            vertices->elements(),
                                            gfx::Triangles(),
                                            std::move(indices),
                                            segments->data(),
                                            segments->size());
            // KLATTRA (2D black flash, the painted-black half): a freshly
            // created prepare target holds UNDEFINED memory until its bake
            // runs — sampling it painted the tile black (viewport-wide at
            // boot when every target is new; per new-tile batch during zoom
            // churn; water survives because the style re-draws it above the
            // relief). Until the bake completes, sample the carried previous
            // bake (bucket re-parse) or the flat-neutral texture (fresh
            // tile); the real shading swaps in the frame after the bake
            // (updateExisting runs every frame).
            const bool prepared = bucket.renderTarget && bucket.renderTarget->hasCompletedRender();
            drawable.setTexture(prepared ? bucket.renderTarget->getTexture() : unbakedFallback,
                                idHillshadeImageTexture);
            drawable.setEnabled(prepared || unbakedFallback != nullptr);

            return true;
        };
        if (updateTile(renderPass, tileID, std::move(updateExisting))) {
            continue;
        }

        hillshadeBuilder->setShader(hillshadeShader);
        hillshadeBuilder->setEnableDepth(false);
        hillshadeBuilder->setColorMode(gfx::ColorMode::alphaBlended());
        hillshadeBuilder->setCullFaceMode(gfx::CullFaceMode::disabled());
        hillshadeBuilder->setRenderPass(renderPass);
        hillshadeBuilder->setVertexAttributes(buildVertexAttributes());
        hillshadeBuilder->setRawVertices({}, vertices->elements(), gfx::AttributeDataType::Short2);
        hillshadeBuilder->setSegments(gfx::Triangles(), indices->vector(), segments->data(), segments->size());
        const bool bucketPrepared = bucket.renderTarget && bucket.renderTarget->hasCompletedRender();
        hillshadeBuilder->setTexture(
            bucketPrepared ? bucket.renderTarget->getTexture() : unbakedFallback, idHillshadeImageTexture);

        hillshadeBuilder->flush(context);

        for (auto& drawable : hillshadeBuilder->clearDrawables()) {
            if (activeTerrain && activeTerrain->hasElevationCoverage(tileID)) {
                // Skip main-pass — terrain mesh drapes hillshade via the
                // drape-pass variant emitted below. See cleanup-on-terrain
                // block above. Drawable falls out of scope here and is
                // destroyed. When this tile has no DEM coverage, fall
                // through to the main-pass emit so hillshade still renders.
                continue;
            }
            drawable->setTileID(tileID);
            drawable->setLayerTweaker(layerTweaker);
            // See updateExisting above: carried/neutral texture until baked.
            drawable->setEnabled(bucketPrepared || unbakedFallback != nullptr);

            tileLayerGroup->addDrawable(renderPass, tileID, std::move(drawable));
            ++stats.drawablesAdded;
        }
    }
}

} // namespace mbgl
