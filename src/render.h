// TotalThumbs - software renderer (no GPU / no driver dependency)
#pragma once
#include "geom.h"

namespace tt {

struct RenderParams {
    int size = 256;
    std::string badge;     // e.g. "STL"; empty = no badge
    bool showBadge = true;
};

// Renders the model into size*size pixels (0xAARRGGBB, straight alpha, top-down).
// Returns false if the model produced nothing drawable.
bool RenderModel(Model& m, const RenderParams& rp, std::vector<uint32_t>& out, const Deadline& dl);

// Generic "3D file" icon (grey cube + badge). Never fails.
void RenderFallback(const RenderParams& rp, std::vector<uint32_t>& out);

}  // namespace tt
