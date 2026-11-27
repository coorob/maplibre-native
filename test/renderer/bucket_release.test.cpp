#include <mbgl/test/util.hpp>
#include <mbgl/test/stub_geometry_tile_feature.hpp>

#include <mbgl/gfx/index_vector.hpp>
#include <mbgl/gfx/vertex_vector.hpp>
#include <mbgl/renderer/buckets/fill_bucket.hpp>
#include <mbgl/renderer/buckets/line_bucket.hpp>
#include <mbgl/style/conversion/json.hpp>
#include <mbgl/style/conversion/layer.hpp>
#include <mbgl/style/layers/fill_layer.hpp>
#include <mbgl/style/layers/fill_layer_impl.hpp>
#include <mbgl/style/layers/fill_layer_properties.hpp>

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
