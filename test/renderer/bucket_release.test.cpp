#include <mbgl/test/util.hpp>
#include <mbgl/test/map_adapter.hpp>
#include <mbgl/test/stub_file_source.hpp>
#include <mbgl/test/stub_geometry_tile_feature.hpp>

#include <mbgl/gfx/backend_scope.hpp>
#include <mbgl/gfx/command_encoder.hpp>
#include <mbgl/gfx/context.hpp>
#include <mbgl/gfx/headless_frontend.hpp>
#include <mbgl/gfx/index_vector.hpp>
#include <mbgl/gfx/renderable.hpp>
#include <mbgl/gfx/renderer_backend.hpp>
#include <mbgl/gfx/upload_pass.hpp>
#include <mbgl/gfx/vertex_vector.hpp>
#include <mbgl/map/camera.hpp>
#include <mbgl/map/map_options.hpp>
#include <mbgl/renderer/buckets/fill_bucket.hpp>
#include <mbgl/renderer/buckets/line_bucket.hpp>
#include <mbgl/style/conversion/json.hpp>
#include <mbgl/style/conversion/layer.hpp>
#include <mbgl/style/layers/fill_layer.hpp>
#include <mbgl/style/layers/fill_layer_impl.hpp>
#include <mbgl/style/layers/fill_layer_properties.hpp>
#include <mbgl/style/layers/line_layer.hpp>
#include <mbgl/style/layers/line_layer_impl.hpp>
#include <mbgl/style/layers/line_layer_properties.hpp>
#include <mbgl/style/style.hpp>
#include <mbgl/util/image.hpp>
#include <mbgl/util/run_loop.hpp>

using namespace mbgl;

namespace {

struct StubVertexBuffer final : gfx::VertexBufferBase {};
struct StubIndexBuffer final : gfx::IndexBufferBase {};

std::unique_ptr<FillBucket> makeDataDrivenFillBucket(const std::string& fillColor) {
    style::conversion::Error error;
    auto layer = style::conversion::convertJSON<std::unique_ptr<style::Layer>>(
        R"({"type": "fill", "id": "fill", "source": "s", "paint": {"fill-color": )" + fillColor + "}}", error);
    EXPECT_TRUE(layer) << error.message;

    style::FillPaintProperties::PossiblyEvaluated evaluated;
    evaluated.get<style::FillColor>() = PossiblyEvaluatedPropertyValue<Color>(
        static_cast<style::FillLayer&>(**layer).getFillColor().asExpression());
    Immutable<style::LayerProperties> layerProperties = makeMutable<style::FillLayerProperties>(
        staticImmutableCast<style::FillLayer::Impl>(layer.value()->baseImpl),
        CrossfadeParameters{},
        std::move(evaluated));
    auto bucket = std::make_unique<FillBucket>(
        FillBucket::PossiblyEvaluatedLayoutProperties{},
        std::map<std::string, Immutable<style::LayerProperties>>{{"fill", layerProperties}},
        5.0f,
        1);

    GeometryCollection polygon{{{0, 0}, {0, 1}, {1, 1}}};
    bucket->addFeature(StubGeometryTileFeature{{}, FeatureType::Polygon, polygon, PropertyMap{{"c", "red"}}},
                       polygon,
                       {},
                       PatternLayerMap(),
                       0,
                       CanonicalTileID(0, 0, 0));
    return bucket;
}

} // namespace

TEST(BucketRelease, VertexAndIndexVectorsFreeCpuCopyOnceUploaded) {
    auto bucket = makeDataDrivenFillBucket(R"(["to-color", ["get", "c"]])");
    const auto vertexCount = bucket->vertices.elements();
    const auto indexCount = bucket->triangles.elements();
    ASSERT_GT(vertexCount, 0u);
    ASSERT_GT(indexCount, 0u);

    // Mark layout final before GPU upload: CPU copies stay until buffers are attached.
    bucket->sharedVertices->release();
    bucket->sharedTriangles->release();
    for (auto& pair : bucket->paintPropertyBinders) {
        pair.second.release();
    }
    EXPECT_EQ(vertexCount, bucket->vertices.vector().size());
    EXPECT_TRUE(bucket->vertices.hasRawData());

    bucket->vertices.setBuffer(std::make_unique<StubVertexBuffer>());
    bucket->triangles.setBuffer(std::make_unique<StubIndexBuffer>());
    bucket->triangles.setDirty(false);

    EXPECT_EQ(0u, bucket->vertices.vector().capacity());
    EXPECT_EQ(vertexCount, bucket->vertices.elements());
    EXPECT_FALSE(bucket->vertices.hasRawData());
    EXPECT_EQ(0u, bucket->triangles.vector().capacity());
    EXPECT_EQ(indexCount, bucket->triangles.elements());
    EXPECT_THROW(bucket->vertices.at(0), std::logic_error);
    EXPECT_THROW(bucket->triangles.data(), std::logic_error);

    const auto& paint = bucket->paintPropertyBinders.at("fill").interleavedVertexBuffer.sharedVertexVector;
    const auto paintCount = paint->elements();
    ASSERT_GT(paintCount, 0u);
    paint->setBuffer(std::make_unique<StubVertexBuffer>());
    EXPECT_EQ(0u, paint->vector().capacity());
    EXPECT_EQ(paintCount, paint->elements());
    EXPECT_FALSE(paint->hasRawData());
    EXPECT_THROW(paint->data(), std::logic_error);
}

TEST(BucketRelease, FeatureStatePaintDataIsRetained) {
    auto bucket = makeDataDrivenFillBucket(
        R"(["to-color", ["case", ["boolean", ["feature-state", "hover"], false], "red", "blue"]])");
    for (auto& pair : bucket->paintPropertyBinders) {
        pair.second.release();
    }
    const auto& paint = bucket->paintPropertyBinders.at("fill").interleavedVertexBuffer.sharedVertexVector;
    const auto paintCount = paint->elements();
    ASSERT_GT(paintCount, 0u);
    paint->setBuffer(std::make_unique<StubVertexBuffer>());
    EXPECT_EQ(paintCount, paint->vector().size());
    EXPECT_TRUE(paint->hasRawData());
}

namespace {

std::unique_ptr<LineBucket> makeLineBucket(const std::string& layerId) {
    style::conversion::Error error;
    auto layer = style::conversion::convertJSON<std::unique_ptr<style::Layer>>(
        R"({"type": "line", "id": ")" + layerId +
            R"(", "source": "s", "paint": {"line-color": ["to-color", ["get", "c"]]}})",
        error);
    EXPECT_TRUE(layer) << error.message;

    style::LinePaintProperties::PossiblyEvaluated evaluated;
    evaluated.get<style::LineColor>() = PossiblyEvaluatedPropertyValue<Color>(
        static_cast<style::LineLayer&>(**layer).getLineColor().asExpression());
    Immutable<style::LayerProperties> layerProperties = makeMutable<style::LineLayerProperties>(
        staticImmutableCast<style::LineLayer::Impl>(layer.value()->baseImpl),
        CrossfadeParameters{},
        std::move(evaluated));
    auto bucket = std::make_unique<LineBucket>(
        LineBucket::PossiblyEvaluatedLayoutProperties{},
        std::map<std::string, Immutable<style::LayerProperties>>{{layerId, layerProperties}},
        10.0f,
        1);

    GeometryCollection line{{{0, 0}, {500, 500}, {1000, 1000}}};
    bucket->addFeature(StubGeometryTileFeature{{}, FeatureType::LineString, line, PropertyMap{{"c", "red"}}},
                       line,
                       {},
                       PatternLayerMap(),
                       0,
                       CanonicalTileID(10, 0, 0));
    return bucket;
}

std::string makeFlatDEMTileForLineLift() {
    PremultipliedImage image({64, 64});
    for (uint32_t i = 0; i < 64 * 64; ++i) {
        uint8_t* px = image.data.get() + i * 4;
        px[0] = 1;
        px[1] = 134;
        px[2] = 160;
        px[3] = 255;
    }
    return encodePNG(image);
}

} // namespace

TEST(BucketRelease, NonLiftedLineBucketFreesCpuVerticesOnceUploaded) {
    util::RunLoop loop;
    HeadlessFrontend frontend{{64, 64}, 1};
    auto bucket = makeLineBucket("roads");
    const auto vertexCount = bucket->vertices.elements();
    const auto indexCount = bucket->triangles.elements();
    ASSERT_GT(vertexCount, 0u);
    ASSERT_GT(indexCount, 0u);

    {
        gfx::BackendScope scope{*frontend.getBackend()};
        auto encoder = frontend.getBackend()->getContext().createCommandEncoder();
        auto uploadPass = encoder->createUploadPass("test", frontend.getBackend()->getDefaultRenderable());
        bucket->upload(*uploadPass);
    }
    bucket->vertices.setBuffer(std::make_unique<StubVertexBuffer>());
    bucket->triangles.setBuffer(std::make_unique<StubIndexBuffer>());
    bucket->triangles.setDirty(false);

    EXPECT_FALSE(bucket->vertices.hasRawData());
    EXPECT_THROW(bucket->vertices.at(0), std::logic_error);
    EXPECT_FALSE(bucket->triangles.hasRawData());
    EXPECT_THROW(bucket->triangles.data(), std::logic_error);
}

TEST(BucketRelease, TerrainLiftedLineBucketRetainsCpuVerticesAfterUpload) {
    util::RunLoop loop;
    HeadlessFrontend frontend{{64, 64}, 1};
    auto bucket = makeLineBucket("trail-active__terrain-lift");
    const auto vertexCount = bucket->vertices.elements();
    const auto indexCount = bucket->triangles.elements();
    ASSERT_GT(vertexCount, 0u);
    ASSERT_GT(indexCount, 0u);

    {
        gfx::BackendScope scope{*frontend.getBackend()};
        auto encoder = frontend.getBackend()->getContext().createCommandEncoder();
        auto uploadPass = encoder->createUploadPass("test", frontend.getBackend()->getDefaultRenderable());
        bucket->upload(*uploadPass);
    }
    bucket->vertices.setBuffer(std::make_unique<StubVertexBuffer>());
    bucket->triangles.setBuffer(std::make_unique<StubIndexBuffer>());
    bucket->triangles.setDirty(false);

    // Lifted line buckets must keep CPU vertices for refreshLiftedElevations(),
    // while still releasing triangles and paint property binders.
    EXPECT_TRUE(bucket->vertices.hasRawData());
    EXPECT_EQ(vertexCount, bucket->vertices.vector().size());
    EXPECT_NO_THROW((void)std::as_const(bucket->vertices).at(0));

    EXPECT_FALSE(bucket->triangles.hasRawData());
    EXPECT_THROW(bucket->triangles.data(), std::logic_error);

    const auto& paint = bucket->paintPropertyBinders.at("trail-active__terrain-lift")
                            .interleavedVertexBuffer.sharedVertexVector;
    const auto paintCount = paint->elements();
    ASSERT_GT(paintCount, 0u);
    paint->setBuffer(std::make_unique<StubVertexBuffer>());
    EXPECT_FALSE(paint->hasRawData());
}

TEST(BucketRelease, TerrainLiftedLineRendersWhenDEMArrivesAfterInitialUpload) {
    util::RunLoop loop;
    auto fileSource = std::make_shared<StubFileSource>(ResourceOptions::Default(), ClientOptions());
    const std::string tile = makeFlatDEMTileForLineLift();
    bool serveDem = false;
    fileSource->tileResponse = [&serveDem, tile](const Resource&) {
        Response res;
        if (serveDem) {
            res.data = std::make_shared<std::string>(tile);
        } else {
            res.noContent = true;
        }
        return res;
    };

    constexpr const char* kLiftedStyle = R"JSON({
      "version": 8,
      "sources": {
        "dem": {
          "type": "raster-dem",
          "tiles": ["http://example.com/dem/{z}/{x}/{y}.png"],
          "tileSize": 256,
          "maxzoom": 12
        },
        "trail": {
          "type": "geojson",
          "data": {
            "type": "Feature",
            "geometry": {
              "type": "LineString",
              "coordinates": [[-2.0, 0.0], [2.0, 0.0]]
            }
          }
        }
      },
      "terrain": { "source": "dem", "exaggeration": 1.0 },
      "layers": [
        { "id": "bg", "type": "background", "paint": { "background-color": "#0000ff" } },
        {
          "id": "trail-active__terrain-lift",
          "type": "line",
          "source": "trail",
          "paint": { "line-color": "#ff0000", "line-width": 8 }
        }
      ]
    })JSON";

    HeadlessFrontend frontend{{256, 256}, 1};
    MapAdapter map(frontend,
                   MapObserver::nullObserver(),
                   fileSource,
                   MapOptions().withMapMode(MapMode::Static).withSize(frontend.getSize()));
    map.getStyle().loadJSON(kLiftedStyle);
    map.jumpTo(CameraOptions().withCenter(LatLng{0.0, 0.0}).withZoom(6.0).withPitch(0.0));

    // Initial render without DEM uploads the LineBucket and attaches its GPU buffer.
    for (int i = 0; i < 2; ++i) {
        loop.runOnce();
        (void)frontend.render(map);
    }

    // Now deliver DEM tiles and pitch into 3D: refreshLiftedElevations() must
    // resample bucket.vertices without throwing CPU-vertex-discarded errors.
    serveDem = true;
    map.jumpTo(CameraOptions().withCenter(LatLng{0.0, 0.0}).withZoom(6.1).withPitch(45.0));
    PremultipliedImage img;
    for (int i = 0; i < 4; ++i) {
        loop.runOnce();
        img = frontend.render(map).image;
    }

    uint32_t redPixels = 0;
    for (uint32_t y = 0; y < img.size.height; ++y) {
        for (uint32_t x = 0; x < img.size.width; ++x) {
            const uint8_t* px = img.data.get() + (y * img.size.width + x) * 4;
            if (px[0] > 160 && px[0] > px[1] + 80 && px[0] > px[2] + 80) {
                ++redPixels;
            }
        }
    }
    EXPECT_GT(redPixels, 50u);
}
