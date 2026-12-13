// TotalThumbs - format detection + thumbnail generation entry point (shared by DLL and test tool)
#pragma once
#include "geom.h"

namespace tt {

struct ThumbResult {
    bool rendered = false;   // false = generic placeholder icon was produced
    bool handled = true;     // false = not a 3D file at all (e.g. compiler .obj): let Explorer show its normal icon
    std::string format;      // detected format
    std::string error;       // reason for placeholder
};

// Always fills px with size*size 0xAARRGGBB (straight alpha) pixels. Never throws.
ThumbResult MakeThumbnail(Source& src, const std::wstring& nameHint, int size, bool showBadge, std::vector<uint32_t>& px,
                          double timeLimitSeconds = 25.0);

}  // namespace tt
