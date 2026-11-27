#include <mbgl/test/util.hpp>

#include <mbgl/layout/symbol_projection.hpp>
#include <mbgl/renderer/buckets/symbol_bucket.hpp>
#include <mbgl/util/mat4.hpp>
#include <mbgl/util/math.hpp>

#include <initializer_list>
#include <limits>
#include <numbers>
#include <vector>

using namespace mbgl;

namespace {

PlacedSymbol labelAcrossTheBend() {
    PlacedSymbol symbol(Point<float>{998.3f, 990.2f},
                        0,
                        24.0f,
                        24.0f,
                        {{0.0f, 0.0f}},
                        WritingModeType::Horizontal,
                        GeometryCoordinates{{653, -970}, {1000, 1000}, {653, 2970}},
                        {},
                        std::nullopt);
    symbol.glyphOffsets = {-77.0f, -55.0f, -33.0f, -11.0f, 11.0f, 33.0f, 55.0f, 77.0f};
    return symbol;
}

mat4 screenSeenAlongY(const double shrink) {
    mat4 m;
    matrix::identity(m);
    matrix::scale(m, m, 1.0, shrink, 1.0);
    return m;
}

PlacementResult place(const mat4& labelPlaneMatrix, const float turnLimit, std::size_t* vertices = nullptr) {
    const PlacedSymbol symbol = labelAcrossTheBend();
    mat4 identity;
    matrix::identity(identity);
    gfx::VertexVector<gfx::Vertex<SymbolDynamicLayoutAttributes>> dynamicVertexArray;
    const PlacementResult result = placeGlyphsAlongLine(symbol,
                                                        24.0f,
                                                        false,
                                                        false,
                                                        identity,
                                                        labelPlaneMatrix,
                                                        identity,
                                                        dynamicVertexArray,
                                                        project(symbol.anchorPoint, labelPlaneMatrix).first,
                                                        1.0f,
                                                        turnLimit);
    if (vertices) *vertices = dynamicVertexArray.elements();
    return result;
}

} // namespace

TEST(SymbolProjection, TheTurnOfALabelIsItsLargestOverThreeGlyphsInARow) {
    const auto turn = [](std::initializer_list<float> degrees) {
        std::vector<PlacedGlyph> placed;
        float x = 0.0f;
        for (const float angle : degrees) {
            placed.emplace_back(Point<float>{x, 0.0f}, static_cast<float>(util::deg2rad(angle)), std::nullopt);
            x += 10.0f;
        }
        return labelPlaneTurn(placed) * 180.0f / std::numbers::pi_v<float>;
    };

    EXPECT_NEAR(10.0f, turn({5.0f, 10.0f, 15.0f, 20.0f}), 0.01f);
    EXPECT_NEAR(70.0f, turn({0.0f, 0.0f, 70.0f, 70.0f}), 0.01f);
    EXPECT_NEAR(100.0f, turn({0.0f, 50.0f, 100.0f, 100.0f}), 0.01f);
    EXPECT_NEAR(120.0f, turn({0.0f, 60.0f, 0.0f}), 0.01f);
    EXPECT_NEAR(50.0f, turn({0.0f, 50.0f, 50.0f, 100.0f}), 0.01f);
    EXPECT_NEAR(20.0f, turn({350.0f, 10.0f}), 0.01f);

    const float nowhere = -std::numeric_limits<float>::infinity();
    const std::vector<PlacedGlyph> withAGap = {{Point<float>{0, 0}, 0.0f, std::nullopt},
                                               {Point<float>{nowhere, nowhere}, 3.0f, std::nullopt},
                                               {Point<float>{20, 0}, 0.1f, std::nullopt}};
    EXPECT_NEAR(0.1f, labelPlaneTurn(withAGap), 0.0001f);
}

TEST(SymbolProjection, ALabelThatFoldsOnThePitchedScreenIsLeftOut) {
    const float maxAngle = static_cast<float>(util::deg2rad(45.0f));
    const float limit = labelPlaneTurnLimit(maxAngle, false);
    EXPECT_FLOAT_EQ(2.0f * maxAngle, limit);

    std::size_t vertices = 0;
    EXPECT_EQ(PlacementResult::OK, place(screenSeenAlongY(1.0), limit, &vertices));
    EXPECT_GT(vertices, 0u);

    EXPECT_EQ(PlacementResult::OK, place(screenSeenAlongY(0.5), limit, &vertices));
    EXPECT_GT(vertices, 0u);

    EXPECT_EQ(PlacementResult::Folded, place(screenSeenAlongY(0.1), limit, &vertices));
    EXPECT_EQ(0u, vertices);

    EXPECT_EQ(PlacementResult::OK, place(screenSeenAlongY(0.1), std::numeric_limits<float>::infinity(), &vertices));
    EXPECT_GT(vertices, 0u);
}

TEST(SymbolProjection, ALabelLeftOutComesBackOnlyWithinTheMaxAngle) {
    const float maxAngle = static_cast<float>(util::deg2rad(45.0f));
    const float leftOutLimit = labelPlaneTurnLimit(maxAngle, true);
    EXPECT_FLOAT_EQ(maxAngle, leftOutLimit);

    EXPECT_EQ(PlacementResult::OK, place(screenSeenAlongY(0.3), labelPlaneTurnLimit(maxAngle, false)));
    EXPECT_EQ(PlacementResult::Folded, place(screenSeenAlongY(0.3), leftOutLimit));

    EXPECT_EQ(PlacementResult::OK, place(screenSeenAlongY(0.5), leftOutLimit));
}

TEST(SymbolProjection, TheCameraIsAtRestAfterSeveralUpdatesWithTheSameMatrix) {
    std::optional<mat4> lastMatrix;
    uint8_t updatesAtRest = 0;
    mat4 here;
    matrix::identity(here);
    mat4 there = here;
    matrix::translate(there, there, 1.0, 0.0, 0.0);

    EXPECT_FALSE(lineLabelCameraAtRest(lastMatrix, updatesAtRest, here));
    EXPECT_FALSE(lineLabelCameraAtRest(lastMatrix, updatesAtRest, here));
    EXPECT_FALSE(lineLabelCameraAtRest(lastMatrix, updatesAtRest, here));
    EXPECT_TRUE(lineLabelCameraAtRest(lastMatrix, updatesAtRest, here));
    EXPECT_TRUE(lineLabelCameraAtRest(lastMatrix, updatesAtRest, here));
    EXPECT_FALSE(lineLabelCameraAtRest(lastMatrix, updatesAtRest, there));
    EXPECT_FALSE(lineLabelCameraAtRest(lastMatrix, updatesAtRest, here));
}
