/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

// Screen capture through the DXGI Desktop Duplication API.
//
// Only the regions DXGI reports as dirty or moved are copied out of the GPU,
// and moves are reported separately so the server can send them as CopyRect.
//
// Where duplication is unavailable (RDP sessions, some virtual display
// adapters) it falls back to GDI: the screen is BitBlt'd each frame and
// compared tile by tile against the framebuffer. Slower, but it works.

#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include <rfb/Rect.h>
#include <rfb/Region.h>

#include "ServicePolicy.h"

namespace kasmwin {

  struct CursorShape {
    int width = 0, height = 0;
    int hotX = 0, hotY = 0;
    std::vector<uint8_t> rgba; // straight (non-premultiplied) RGBA
  };

  struct CaptureUpdate {
    rfb::Region changed;
    // Moved regions: dest rect plus the offset from source to destination
    struct Move { rfb::Rect dest; rfb::Point delta; };
    std::vector<Move> moves;

    bool cursorPosChanged = false;
    bool cursorVisible = false;
    rfb::Point cursorPos; // relative to the captured output

    bool cursorShapeChanged = false;
    CursorShape cursor;
  };

  class DxgiCapture {
  public:
    enum class Result { NoChange, Updated, Reinitialized, Failed };

    DxgiCapture() = default;
    ~DxgiCapture();
    DxgiCapture(const DxgiCapture &) = delete;
    DxgiCapture &operator=(const DxgiCapture &) = delete;

    // Starts duplicating the given output (0 = primary). Returns false and
    // sets lastError() on failure.
    bool init(int outputIndex);
    // Same, for the output with this GDI device name (e.g. \\.\DISPLAY7).
    // Output indexes change whenever monitors come and go; names do not.
    bool initByName(const std::string &deviceName);
    void shutdown();
    // Drops the duplication (or GDI capture) and re-enumerates adapters and
    // outputs on the next acquire(). For a desktop switch: duplications
    // belong to the desktop they were created on.
    void restart();

    int width() const { return width_; }
    int height() const { return height_; }
    // Position of the output on the Windows virtual desktop
    rfb::Point origin() const { return origin_; }
    const std::string &lastError() const { return error_; }
    const std::string &outputName() const { return outputName_; }
    bool usingGdi() const { return gdi_; }

    // Waits up to timeoutMs for a new frame and copies the changed parts into
    // fb (BGRX, 4 bytes per pixel). On Reinitialized the caller must
    // re-read width()/height() and treat the whole screen as changed.
    // Lost access (mode change, desktop switch, adapter change) is
    // recovered here: outputs are enumerated again, with backoff while it
    // keeps failing, and NoChange is returned in the meantime.
    Result acquire(unsigned timeoutMs, uint8_t *fb, int fbStridePixels, CaptureUpdate &update);

  private:
    bool initAny();
    void releaseDxgi();
    Result recover(unsigned timeoutMs);
    bool initDxgi(int outputIndex);
    bool createDuplication();
    bool initGdi(int outputIndex);
    void releaseGdi();
    Result acquireGdi(unsigned timeoutMs, uint8_t *fb, int fbStride, CaptureUpdate &update);
    void readGdiCursorShape(HCURSOR cursor, CaptureUpdate &update);
    bool copyRects(ID3D11Texture2D *frame, const std::vector<RECT> &rects, uint8_t *fb, int fbStride);
    bool seedFromGdi(uint8_t *fb, int fbStride, CaptureUpdate &update);
    void readCursorShape(CaptureUpdate &update);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutput1> output_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> dupl_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;

    int outputIndex_ = 0;
    std::string deviceName_;   // if set, selects the output instead of the index
    int width_ = 0, height_ = 0;
    rfb::Point origin_;
    std::string outputName_;
    std::string error_;
    bool frameHeld_ = false;
    bool needFullFrame_ = true;
    bool gdiSeeded_ = false;   // the GDI copy that stands in for a first frame

    std::vector<uint8_t> metadata_;
    std::vector<uint8_t> pointerShape_;

    // GDI fallback
    bool gdi_ = false;
    HDC screenDC_ = nullptr;
    HDC memDC_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ oldBitmap_ = nullptr;
    uint8_t *dibBits_ = nullptr;
    HCURSOR lastCursor_ = nullptr;
    POINT lastCursorPos_{-1, -1};
    bool lastCursorVisible_ = false;
    unsigned long long lastDxgiTry_ = 0;

    // Consecutive duplication losses or failed re-creations without a
    // frame in between: retry at once, then 100 ms doubling to 5 s.
    RetryBackoff recovery_{100, 5000};
  };

} // namespace kasmwin
