#include <mbgl/test/util.hpp>

#include <mbgl/map/transform.hpp>
#include <mbgl/renderer/tile_parameters.hpp>
#include <mbgl/renderer/tile_pyramid.hpp>
#include <mbgl/renderer/tile_render_data.hpp>
#include <mbgl/style/sources/vector_source.hpp>
#include <mbgl/tile/tile.hpp>
#include <mbgl/util/constants.hpp>
#include <mbgl/util/identity.hpp>
#include <mbgl/util/run_loop.hpp>

#include <map>
#include <set>

using namespace mbgl;

namespace {

// A tile whose loading state the test sets directly.
class FakeTile final : public Tile {
public:
    explicit FakeTile(const OverscaledTileID& id_)
        : Tile(Kind::Geometry, id_, "source") {}

    std::unique_ptr<TileRenderData> createRenderData() override { return nullptr; }
    void cancel() override {}
    bool layerPropertiesUpdated(const Immutable<style::LayerProperties>&) override { return false; }

    // The cache lookup finished; the data is still being parsed.
    void triedCache() { triedOptional = true; }
    void finishLoading() {
        triedOptional = true;
        loaded = true;
        renderable = true;
    }
};

// One vector source whose only ideal tile is 2/1/1, with the stand-in parent
// 1/0/0 that updateRenderables loads from the cache while 2/1/1 is parsing.
class StandInTest {
public:
    explicit StandInTest(MapMode mode)
        : parameters{.pixelRatio = 1.0,
                     .debugOptions = MapDebugOptions(),
                     .transformState = transform.getState(),
                     .fileSource = nullptr,
                     .mode = mode,
                     .annotationManager = {},
                     .imageManager = nullptr,
                     .glyphManager = nullptr,
                     .prefetchZoomDelta = 0,
                     .threadPool = {Scheduler::GetBackground(), uniqueID}},
          pyramid(parameters.threadPool) {
        transform.resize({256, 256});
        // The middle of 2/1/1, which is 512 px wide at zoom 2: the viewport sees no other tile.
        transform.jumpTo(CameraOptions().withCenter(LatLng{40.979898, -45.0}).withZoom(2.0));
    }

    void update() {
        pyramid.update({},
                       true,
                       false,
                       parameters,
                       *source.baseImpl,
                       util::tileSize_I,
                       {0, 14},
                       std::nullopt,
                       [&](const OverscaledTileID& id, TileObserver*) -> std::unique_ptr<Tile> {
                           auto tile = std::make_unique<FakeTile>(id);
                           tiles[id] = tile.get();
                           return tile;
                       });
    }

    std::set<UnwrappedTileID> rendered() const {
        std::set<UnwrappedTileID> result;
        for (const auto& entry : pyramid.getRenderedTiles()) result.insert(entry.first);
        return result;
    }

    // Plays the warm-cache load: the ideal tile's data comes from the cache but
    // parses slowly, so the parent is fetched as a stand-in, finishes first and
    // is rendered until the ideal tile is ready.
    void loadIdealBehindStandIn() {
        update();
        ASSERT_EQ(1u, tiles.count(ideal));
        tiles[ideal]->triedCache();
        update();
        ASSERT_EQ(1u, tiles.count(parent));
        tiles[parent]->finishLoading();
        update();
        ASSERT_EQ(std::set<UnwrappedTileID>{parent.toUnwrapped()}, rendered());
        tiles[ideal]->finishLoading();
        update();
    }

    const OverscaledTileID ideal{2, 1, 1};
    const OverscaledTileID parent{1, 0, 0};

    util::RunLoop loop;
    util::SimpleIdentity uniqueID;
    Transform transform;
    TileParameters parameters;
    style::VectorSource source{"source", Tileset{{"https://example.com/{z}/{x}/{y}.pbf"}, {0, 14}}};
    TilePyramid pyramid;
    std::map<OverscaledTileID, FakeTile*> tiles;
};

} // namespace

TEST(TilePyramid, StillImageDropsStandInParent) {
    // A still image is taken as soon as every retained tile is loaded. It must
    // show the ideal tile alone: drawing the stand-in parent as well doubles
    // contour lines and darkens translucent fills.
    StandInTest test(MapMode::Static);
    ASSERT_NO_FATAL_FAILURE(test.loadIdealBehindStandIn());

    EXPECT_EQ(std::set<UnwrappedTileID>{test.ideal.toUnwrapped()}, test.rendered());
    EXPECT_TRUE(test.pyramid.isLoaded());
}

TEST(TilePyramid, ContinuousMapHoldsStandInParent) {
    // On screen the cover hold keeps the parent drawn under the newly loaded
    // tile until its other children arrive, which bridges flashes while the
    // camera moves. Only still images go without it.
    StandInTest test(MapMode::Continuous);
    ASSERT_NO_FATAL_FAILURE(test.loadIdealBehindStandIn());

    EXPECT_EQ((std::set<UnwrappedTileID>{test.parent.toUnwrapped(), test.ideal.toUnwrapped()}), test.rendered());
}
