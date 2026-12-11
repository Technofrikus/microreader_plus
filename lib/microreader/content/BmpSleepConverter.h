#pragma once

#include <cstddef>
#include <cstdint>

namespace microreader {

// Called with progress in the inclusive range 0..100 while a 1-bit sleep
// image is being produced.  The callback runs synchronously in the converter.
using BmpSleepProgressCallback = void (*)(int progress_pct, void* context);

// Convert a BMP file to MGR2 format (2bpp, 4-level grayscale encoding).
// Supports 1/2/4/8/16/24/32-bit uncompressed BMPs; scales to out_w×out_h with nearest-neighbor.
// Default output dimensions are 800×480 (backward compatible).
// If out_w or out_h is 0, automatically determine output size from source image:
//   - Portrait source (height > width): rotate 90° CCW, output is height×width
//   - Landscape source: no rotation, output is width×height
// If both out_w and out_h are positive, the image will be scaled to COVER the target
// (scale to fill, then crop excess from edges) to avoid white borders.
// Returns true on success; on failure any partial output file is removed.
bool convert_bmp_to_mgr2(const char* bmp_path, const char* mgr_out_path,
                          int out_w = 800, int out_h = 480);

// Convert a BMP file to MGR2 format as TWO pre-split 1-bit planes (BW then RED),
// ready to upload without runtime decoding. Same geometry rules as above.
// The output carries NO format byte; the format is identified by the file NAME:
//   *.mgr    = legacy 2bpp packed (needs runtime decode)
//   *.1b.mgr = two 1-bit planes (no decode needed)
//
// bw_buf/red_buf: optional caller memory for the two output planes, each
// plane_buf_size bytes. On the device pass the two framebuffers: the heap
// rarely has room for two ~52KB planes, and without them the conversion falls
// back to a path that rescans a portrait source ~50 times. Buffers that are
// missing or too small are replaced by heap allocations.
// Returns true on success; on failure any partial output file is removed.
bool convert_bmp_to_mgr2_1bit(const char* bmp_path, const char* mgr_out_path,
                              int out_w = 800, int out_h = 480,
                              BmpSleepProgressCallback progress = nullptr,
                              void* progress_context = nullptr,
                              int progress_step = 25,
                              uint8_t* bw_buf = nullptr,
                              uint8_t* red_buf = nullptr,
                              size_t plane_buf_size = 0);

}  // namespace microreader
