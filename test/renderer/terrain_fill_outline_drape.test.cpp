#include <mbgl/test/util.hpp>
#include <mbgl/test/stub_file_source.hpp>
#include <mbgl/test/map_adapter.hpp>

#include <mbgl/gfx/headless_frontend.hpp>
#include <mbgl/map/camera.hpp>
#include <mbgl/map/map_options.hpp>
#include <mbgl/style/style.hpp>
#include <mbgl/util/image.hpp>
#include <mbgl/util/run_loop.hpp>

using namespace mbgl;

namespace {

std::string makeFlatDEMTile() {
    PremultipliedImage image({64, 64});
    for (uint32_t i = 0; i < 64 * 64; ++i) {
        uint8_t* px = image.data.get() + i * 4;
        // 0m elevation in mapbox RGB: (1*65536 + 134*256 + 160) * 0.1 - 10000 = 0
        px[0] = 1;
        px[1] = 134;
        px[2] = 160;
        px[3] = 255;
    }
    return encodePNG(image);
}

constexpr const char* kStyle = R"JSON({
  "version": 8,
  "sources": {
    "dem": {
      "type": "raster-dem",
      "tiles": ["http://example.com/dem/{z}/{x}/{y}.png"],
      "tileSize": 256,
      "maxzoom": 12
    },
    "box": {
      "type": "geojson",
      "data": {
        "type": "Feature",
        "geometry": {
          "type": "Polygon",
          "coordinates": [[
            [-2.0, -2.0],
            [2.0, -2.0],
            [2.0, 2.0],
            [-2.0, 2.0],
            [-2.0, -2.0]
          ]]
        }
      }
    }
  },
  "terrain": {
    "source": "dem",
    "exaggeration": 1.0
  },
  "layers": [
    {
      "id": "bg",
      "type": "background",
      "paint": { "background-color": "#0000ff" }
    },
    {
      "id": "outlined-fill",
      "type": "fill",
      "source": "box",
      "paint": {
        "fill-color": "#00ff00",
        "fill-outline-color": "#ff0000"
      }
    }
  ]
})JSON";

} // namespace

// Regression test for upstream #5099: RenderTarget must bind `world_size` matching
// the offscreen drape texture rather than the screen framebuffer so fill-outline
// shaders land on the polygon edges in non-square viewports on 3D terrain.
TEST(TerrainFillOutlineDrape, RendersFillOutlineOnNonSquareViewport) {
    util::RunLoop loop;
    auto fileSource = std::make_shared<StubFileSource>(ResourceOptions::Default(), ClientOptions());
    const std::string tile = makeFlatDEMTile();
    fileSource->tileResponse = [tile](const Resource&) {
        Response res;
        res.data = std::make_shared<std::string>(tile);
        return res;
    };

    // Deliberately non-square and different from the 512x512/256x256 drape texture size.
    HeadlessFrontend frontend{{320, 200}, 1};
    MapAdapter map(frontend,
                   MapObserver::nullObserver(),
                   fileSource,
                   MapOptions().withMapMode(MapMode::Static).withSize(frontend.getSize()));
    map.getStyle().loadJSON(kStyle);
    map.jumpTo(CameraOptions().withCenter(LatLng{0.0, 0.0}).withZoom(5.0).withPitch(30.0));

    PremultipliedImage img;
    for (int i = 0; i < 4; ++i) {
        loop.runOnce();
        img = frontend.render(map).image;
    }

    uint32_t redOutlinePixels = 0;
    uint32_t greenFillPixels = 0;
    for (uint32_t y = 0; y < img.size.height; ++y) {
        for (uint32_t x = 0; x < img.size.width; ++x) {
            const uint8_t* px = img.data.get() + (y * img.size.width + x) * 4;
            if (px[0] > 140 && px[0] > px[1] + 40) {
                ++redOutlinePixels;
            } else if (px[1] > 140 && px[1] > px[0] + 40 && px[1] > px[2] + 40) {
                ++greenFillPixels;
            }
        }
    }

    EXPECT_GT(greenFillPixels, 100u);
    EXPECT_GT(redOutlinePixels, 20u);
}
