// TotalThumbs - image decoding through WIC (PNG / JPEG / WebP / BMP / ...), used for model textures
// and for thumbnails embedded in 3MF packages.
#pragma once
#include <cstdint>
#include <vector>

namespace tt {

struct Image {
    int w = 0, h = 0;
    std::vector<uint32_t> px;  // 0xAARRGGBB, straight alpha, top-down
    bool valid() const { return w > 0 && h > 0 && px.size() == (size_t)w * h; }
    // wrapMode: 0 repeat, 1 clamp, 2 mirror (glTF sampler semantics). Bilinear.
    uint32_t sample(double u, double v, int wrapS = 0, int wrapT = 0) const;
    uint32_t average() const;  // cached after the first call (px must not change afterwards)

private:
    mutable uint32_t avg_ = 0;
    mutable bool avgDone_ = false;
};

// Decodes an encoded image from memory, downscaling so that max(w,h) <= maxDim.
bool DecodeImage(const uint8_t* data, size_t n, int maxDim, Image& out);

// Letterboxes an image into an N x N straight-alpha thumbnail.
void ImageToThumb(const Image& img, int N, std::vector<uint32_t>& out);

}  // namespace tt
