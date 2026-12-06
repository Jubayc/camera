#pragma once

#include "super_res.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>

namespace fixture {

namespace sr = rawcamera::sr;
constexpr int width = 384, height = 256, count = 8;
constexpr float shot = 0.00016f, read = 0.000012f;
constexpr std::array<float, 4> gains = {1.32f, 1.05f, 0.96f, 1.18f};
constexpr sr::Calibration calibration{
    2, 64, 1023, gains, {shot, shot, shot, shot}, {read, read, read, read}};

struct Camera { float dx, dy, shear; };
constexpr Camera cameras[count] = {
    {0, 0, 0}, {2.65f, -1.32f, 2.4f}, {-1.35f, 2.64f, -3.1f},
    {0.52f, 1.11f, 1.7f}, {3.05f, 1.68f, -2.2f}, {-2.80f, -2.55f, 2.9f},
    {1.76f, -0.74f, -2.8f}, {-0.42f, -1.85f, 1.4f}};

struct Point { float x, y; };

inline Point toScene(int frame, float x, float y, int h) {
  const Camera camera = cameras[frame];
  const float sceneY = y - camera.dy;
  return {x - camera.dx - camera.shear * (sceneY / h - 0.5f), sceneY};
}

inline Point project(int frame, Point scene, int h) {
  const Camera camera = cameras[frame];
  return {scene.x + camera.dx + camera.shear * (scene.y / h - 0.5f), scene.y + camera.dy};
}

inline bool inBox(Point p, float x0, float y0, float x1, float y1) {
  return p.x > x0 && p.x < x1 && p.y > y0 && p.y < y1;
}

inline float edge(float x) { return std::clamp(x + 0.5f, 0.0f, 1.0f); }

// RGB is the continuous, optically filtered scene in white-balanced linear units.
// The CFA is applied only after projecting each sensor site into the scene.
inline std::array<float, 3> color(Point p, int frame, int w, int h) {
  const float x = p.x, y = p.y;
  const float base = 0.40f + 0.09f * std::sin(0.103f*x + 0.084f*y)
      + 0.08f * std::sin(0.08f*x - 0.153f*y + 1.8f*std::sin(0.045f*y))
      + 0.055f * std::sin(0.255f*x + 0.18f*y + 2.0f*std::sin(0.037f*x))
      + 0.045f * std::sin(0.39f*y - 0.16f*x);
  std::array<float, 3> rgb = {
      base + 0.06f*std::sin(0.083f*x + 0.05f*y),
      base + 0.04f*std::cos(0.075f*x - 0.09f*y),
      base - 0.07f*std::sin(0.03f*x - 0.12f*y)};
  if (inBox(p, 0.08f*w, 0.15f*h, 0.3f*w, 0.42f*h)) {
    rgb = {0.29f, 0.36f, 0.47f};
  }
  if (inBox(p, 0.38f*w, 0.12f*h, 0.85f*w, 0.37f*h)) {
    // Independent colored detail above red/blue's single-frame axial Nyquist limit.
    rgb[0] += 0.10f*std::sin(1.95f*x + 0.21f*y);
    rgb[2] += 0.08f*std::sin(0.16f*x + 1.84f*y);
  }
  const float left = w * (0.25f + 0.042f*frame);
  const float top = h * 0.57f;
  const float opacity = edge(x - left) * edge(left + 0.16f*w - x)
      * edge(y - top) * edge(top + 0.18f*h - y);
  const float stripe = 0.04f*std::sin(0.35f*x + 0.17f*y);
  const std::array<float, 3> foreground{0.78f + stripe, 0.18f + stripe, 0.09f};
  for (int c = 0; c < 3; ++c) rgb[c] += opacity*(foreground[c] - rgb[c]);
  return rgb;
}

struct Plane {
  int width, height, rowStride, pixelStride;
  std::vector<uint8_t> bytes;

  sr::Frame view() const { return {bytes.data(), width, height, rowStride, pixelStride}; }
  void set(int x, int y, uint16_t code) {
    const size_t i = size_t(y)*rowStride + x*pixelStride;
    bytes[i] = static_cast<uint8_t>(code);
    bytes[i+1] = static_cast<uint8_t>(code >> 8);
  }
};

inline Plane makePlane(int frame, int w, int h, bool packed) {
  // Padding and unused pixel bytes intentionally have a non-image value.
  const int pixelStride = packed ? 2 : 4;
  const int rowStride = w*pixelStride + (packed ? 0 : 13);
  Plane plane{w, h, rowStride, pixelStride, std::vector<uint8_t>(size_t(rowStride)*h, 0xcd)};
  std::mt19937 engine(48613 + frame*191);
  std::normal_distribution<float> gaussian(0, 1);
  constexpr int channels[4] = {1, 2, 0, 1};  // GBRG
  constexpr int gainOrder[4] = {1, 3, 0, 2};
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const auto rgb = color(toScene(frame, float(x), float(y), h), frame, w, h);
      const int site = 2*(y & 1) + (x & 1);
      const float signal = rgb[channels[site]] / gains[gainOrder[site]];
      const float noisy = signal + gaussian(engine)*std::sqrt(shot*signal + read);
      plane.set(x, y, uint16_t(std::lround(64 + 959 * std::clamp(noisy, 0.0f, 1.0f))));
    }
  }
  return plane;
}

inline void exportBurst(const std::filesystem::path& directory, int w, int h) {
  if (!std::filesystem::is_directory(directory) || w < 32 || h < 32 ||
      w > 4000 || h > 3000 || (w & 1) || (h & 1)) {
    throw std::invalid_argument("Provide an existing directory and even dimensions between 32 and 4000x3000");
  }
  for (int f = 0; f < count; ++f) {
    auto plane = makePlane(f, w, h, true);
    std::ofstream out(directory / ("frame" + std::to_string(f) + ".raw"), std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.write(reinterpret_cast<const char*>(plane.bytes.data()), std::streamsize(plane.bytes.size()));
    out.close();
  }
}

}  // namespace fixture
