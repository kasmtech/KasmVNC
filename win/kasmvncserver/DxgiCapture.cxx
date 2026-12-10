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

#include "DxgiCapture.h"

#include <algorithm>
#include <cstring>

#include <rfb/LogWriter.h>

using Microsoft::WRL::ComPtr;
using namespace kasmwin;

static rfb::LogWriter vlog("DxgiCapture");

namespace {
  std::string hrString(const char *what, HRESULT hr) {
    char buf[160];
    snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08lx)", what, static_cast<unsigned long>(hr));
    return buf;
  }

  unsigned long long nowMs() { return GetTickCount64(); }

  // Log the first failure of a streak and then every power of two, so a
  // persistent failure leaves a trace without flooding the log.
  bool worthLogging(unsigned failures) { return (failures & (failures - 1)) == 0; }
}

DxgiCapture::~DxgiCapture()
{
  shutdown();
}

void DxgiCapture::releaseDxgi()
{
  if (dupl_ && frameHeld_)
    dupl_->ReleaseFrame();
  frameHeld_ = false;
  staging_.Reset();
  dupl_.Reset();
  output_.Reset();
  context_.Reset();
  device_.Reset();
}

void DxgiCapture::shutdown()
{
  releaseDxgi();
  releaseGdi();
  recovery_.succeeded();
}

void DxgiCapture::restart()
{
  // Everything that belongs to the old desktop or adapter goes; the next
  // acquire() re-enumerates through the recovery path, at once.
  releaseDxgi();
  releaseGdi();
  recovery_.failed(nowMs());
}

bool DxgiCapture::init(int outputIndex)
{
  shutdown();
  outputIndex_ = outputIndex;
  deviceName_.clear();
  return initAny();
}

bool DxgiCapture::initByName(const std::string &deviceName)
{
  shutdown();
  outputIndex_ = -1;
  deviceName_ = deviceName;
  return initAny();
}

bool DxgiCapture::initAny()
{
  const int outputIndex = outputIndex_;

  if (initDxgi(outputIndex))
    return true;

  // On the secure desktop GDI fails too; keep retrying duplication instead.
  if (error_.find("access denied") != std::string::npos)
    return false;

  vlog.info("%s; falling back to GDI capture", error_.c_str());
  shutdown();
  return initGdi(outputIndex);
}

void DxgiCapture::releaseGdi()
{
  if (memDC_) {
    if (oldBitmap_)
      SelectObject(memDC_, oldBitmap_);
    DeleteDC(memDC_);
  }
  if (dib_)
    DeleteObject(dib_);
  if (screenDC_)
    ReleaseDC(nullptr, screenDC_);
  memDC_ = nullptr;
  screenDC_ = nullptr;
  dib_ = nullptr;
  oldBitmap_ = nullptr;
  dibBits_ = nullptr;
  gdi_ = false;
}

namespace {
  struct MonitorList {
    std::vector<MONITORINFOEXW> monitors;
  };

  BOOL CALLBACK collectMonitor(HMONITOR mon, HDC, LPRECT, LPARAM param)
  {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi))
      reinterpret_cast<MonitorList *>(param)->monitors.push_back(mi);
    return TRUE;
  }

  std::string narrowName(const wchar_t *name)
  {
    char buf[64];
    if (!WideCharToMultiByte(CP_UTF8, 0, name, -1, buf, sizeof(buf), nullptr, nullptr))
      return std::string();
    return buf;
  }

  // By GDI name if one is given, else by index with the primary first,
  // matching DXGI's usual numbering.
  bool findMonitor(int index, const std::string &name, MONITORINFOEXW &out)
  {
    MonitorList list;
    EnumDisplayMonitors(nullptr, nullptr, collectMonitor, reinterpret_cast<LPARAM>(&list));
    if (!name.empty()) {
      for (const MONITORINFOEXW &m : list.monitors) {
        if (_stricmp(narrowName(m.szDevice).c_str(), name.c_str()) == 0) {
          out = m;
          return true;
        }
      }
      return false;
    }
    std::stable_partition(list.monitors.begin(), list.monitors.end(),
                          [](const MONITORINFOEXW &m) { return (m.dwFlags & MONITORINFOF_PRIMARY) != 0; });
    if (index < 0 || index >= static_cast<int>(list.monitors.size()))
      return false;
    out = list.monitors[index];
    return true;
  }
}

bool DxgiCapture::initGdi(int outputIndex)
{
  MONITORINFOEXW mi;
  if (!findMonitor(outputIndex, deviceName_, mi)) {
    error_ = deviceName_.empty() ? "no monitor with index " + std::to_string(outputIndex)
                                 : "no monitor named " + deviceName_;
    return false;
  }

  char name[64];
  WideCharToMultiByte(CP_UTF8, 0, mi.szDevice, -1, name, sizeof(name), nullptr, nullptr);
  outputName_ = name;
  origin_ = rfb::Point(mi.rcMonitor.left, mi.rcMonitor.top);
  width_ = mi.rcMonitor.right - mi.rcMonitor.left;
  height_ = mi.rcMonitor.bottom - mi.rcMonitor.top;

  screenDC_ = GetDC(nullptr);
  memDC_ = screenDC_ ? CreateCompatibleDC(screenDC_) : nullptr;
  if (!memDC_) {
    error_ = "GDI: cannot create a device context";
    releaseGdi();
    return false;
  }

  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = width_;
  bi.bmiHeader.biHeight = -height_; // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void *bits = nullptr;
  dib_ = CreateDIBSection(screenDC_, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib_) {
    error_ = "GDI: CreateDIBSection failed";
    releaseGdi();
    return false;
  }
  dibBits_ = static_cast<uint8_t *>(bits);
  oldBitmap_ = SelectObject(memDC_, dib_);

  gdi_ = true;
  lastDxgiTry_ = GetTickCount64();
  needFullFrame_ = true;
  lastCursor_ = nullptr;
  lastCursorPos_ = POINT{-1, -1};
  vlog.info("GDI capture of %s (%dx%d at %d,%d)", outputName_.c_str(), width_, height_, origin_.x, origin_.y);
  return true;
}

DxgiCapture::Result DxgiCapture::acquireGdi(unsigned timeoutMs, uint8_t *fb, int fbStride, CaptureUpdate &update)
{
  // GDI has no change notification, so poll at the caller's frame rate.
  if (timeoutMs)
    Sleep(timeoutMs);

  // Duplication can become available later, e.g. once a display wakes up.
  const unsigned long long now = GetTickCount64();
  if (now - lastDxgiTry_ >= 30000) {
    lastDxgiTry_ = now;
    const rfb::Point origin = origin_;
    const std::string name = outputName_;
    const int w = width_, h = height_;
    if (initDxgi(outputIndex_)) {
      releaseGdi();
      vlog.info("Desktop duplication is available again; leaving GDI capture");
      return Result::Reinitialized;
    }
    staging_.Reset();
    dupl_.Reset();
    output_.Reset();
    context_.Reset();
    device_.Reset();
    origin_ = origin;
    outputName_ = name;
    width_ = w;
    height_ = h;
  }

  // Resolution or layout change
  MONITORINFOEXW mi;
  if (!findMonitor(outputIndex_, deviceName_, mi) ||
      mi.rcMonitor.right - mi.rcMonitor.left != width_ || mi.rcMonitor.bottom - mi.rcMonitor.top != height_ ||
      mi.rcMonitor.left != origin_.x || mi.rcMonitor.top != origin_.y) {
    vlog.info("Display layout changed, restarting GDI capture");
    releaseGdi();
    if (!initGdi(outputIndex_))
      return Result::Failed;
    return Result::Reinitialized;
  }

  if (!BitBlt(memDC_, 0, 0, width_, height_, screenDC_, origin_.x, origin_.y, SRCCOPY)) {
    // Usually a desktop switch (lock screen, UAC) the caller has not
    // followed yet: start over through the recovery path.
    vlog.info("GDI capture of %s failed (error %lu); recovering", outputName_.c_str(), GetLastError());
    restart();
    return recover(timeoutMs);
  }
  GdiFlush();

  bool updated = false;

  CURSORINFO ci{};
  ci.cbSize = sizeof(ci);
  if (GetCursorInfo(&ci)) {
    const bool visible = (ci.flags & CURSOR_SHOWING) != 0;
    if (visible != lastCursorVisible_ || ci.ptScreenPos.x != lastCursorPos_.x ||
        ci.ptScreenPos.y != lastCursorPos_.y) {
      lastCursorVisible_ = visible;
      lastCursorPos_ = ci.ptScreenPos;
      update.cursorPosChanged = true;
      update.cursorVisible = visible;
      update.cursorPos = rfb::Point(ci.ptScreenPos.x - origin_.x, ci.ptScreenPos.y - origin_.y);
      updated = true;
    }
    if (visible && ci.hCursor && ci.hCursor != lastCursor_) {
      lastCursor_ = ci.hCursor;
      readGdiCursorShape(ci.hCursor, update);
      updated = true;
    }
  }

  // Compare in tiles so a small change only sends a small region.
  const int tile = 64;
  const size_t srcStride = static_cast<size_t>(width_) * 4;
  for (int ty = 0; ty < height_; ty += tile) {
    const int th = std::min(tile, height_ - ty);
    for (int tx = 0; tx < width_; tx += tile) {
      const int tw = std::min(tile, width_ - tx);
      const size_t rowBytes = static_cast<size_t>(tw) * 4;
      bool differs = needFullFrame_;
      for (int y = ty; !differs && y < ty + th; y++) {
        differs = memcmp(fb + (static_cast<size_t>(y) * fbStride + tx) * 4,
                         dibBits_ + y * srcStride + static_cast<size_t>(tx) * 4, rowBytes) != 0;
      }
      if (!differs)
        continue;
      for (int y = ty; y < ty + th; y++) {
        memcpy(fb + (static_cast<size_t>(y) * fbStride + tx) * 4,
               dibBits_ + y * srcStride + static_cast<size_t>(tx) * 4, rowBytes);
      }
      update.changed.assign_union(rfb::Region(rfb::Rect(tx, ty, tx + tw, ty + th)));
      updated = true;
    }
  }
  needFullFrame_ = false;

  return updated ? Result::Updated : Result::NoChange;
}

void DxgiCapture::readGdiCursorShape(HCURSOR cursor, CaptureUpdate &update)
{
  ICONINFO ii{};
  if (!GetIconInfo(cursor, &ii))
    return;

  BITMAP mask{};
  GetObject(ii.hbmMask, sizeof(mask), &mask);
  const int w = mask.bmWidth;
  const int h = ii.hbmColor ? mask.bmHeight : mask.bmHeight / 2;

  // Read a bitmap as top-down 32-bit pixels (monochrome bits become
  // black/white).
  auto readBits = [&](HBITMAP bmp, int rows, std::vector<uint8_t> &out) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -rows;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    out.assign(static_cast<size_t>(w) * rows * 4, 0);
    return GetDIBits(screenDC_, bmp, 0, rows, out.data(), &bi, DIB_RGB_COLORS) == rows;
  };

  std::vector<uint8_t> maskBits, colorBits;
  const bool ok = w > 0 && h > 0 && readBits(ii.hbmMask, ii.hbmColor ? h : h * 2, maskBits) &&
                  (!ii.hbmColor || readBits(ii.hbmColor, h, colorBits));

  if (ok) {
    CursorShape &c = update.cursor;
    c.width = w;
    c.height = h;
    c.hotX = static_cast<int>(ii.xHotspot);
    c.hotY = static_cast<int>(ii.yHotspot);
    c.rgba.resize(static_cast<size_t>(w) * h * 4);

    bool hasAlpha = false;
    for (size_t i = 3; i < colorBits.size() && !hasAlpha; i += 4)
      hasAlpha = colorBits[i] != 0;

    for (int i = 0; i < w * h; i++) {
      uint8_t *out = &c.rgba[static_cast<size_t>(i) * 4];
      const bool andBit = maskBits[static_cast<size_t>(i) * 4] != 0;
      if (ii.hbmColor) {
        const uint8_t *in = &colorBits[static_cast<size_t>(i) * 4];
        out[0] = in[2];
        out[1] = in[1];
        out[2] = in[0];
        if (hasAlpha) {
          out[3] = in[3];
        } else {
          // Masked colour: AND bit set means transparent, or XOR with the
          // screen for a non-black pixel. Show those XOR pixels as opaque.
          const bool black = !in[0] && !in[1] && !in[2];
          out[3] = (andBit && black) ? 0 : 255;
        }
      } else {
        // Monochrome: AND mask on top, XOR mask below.
        const bool xorBit = maskBits[(static_cast<size_t>(i) + static_cast<size_t>(w) * h) * 4] != 0;
        if (andBit && !xorBit) {
          out[0] = out[1] = out[2] = out[3] = 0;
        } else {
          out[0] = out[1] = out[2] = (!andBit && xorBit) ? 255 : 0;
          out[3] = 255;
        }
      }
    }
    update.cursorShapeChanged = true;
  }

  if (ii.hbmMask)
    DeleteObject(ii.hbmMask);
  if (ii.hbmColor)
    DeleteObject(ii.hbmColor);
}

bool DxgiCapture::initDxgi(int outputIndex)
{

  ComPtr<IDXGIFactory1> factory;
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (FAILED(hr)) {
    error_ = hrString("CreateDXGIFactory1", hr);
    return false;
  }

  // Outputs are numbered across all adapters, so a secondary GPU's monitor
  // is still reachable.
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<IDXGIOutput> output;
  int index = 0;
  for (UINT a = 0; !output && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
    ComPtr<IDXGIOutput> candidate;
    for (UINT o = 0; adapter->EnumOutputs(o, &candidate) != DXGI_ERROR_NOT_FOUND; o++) {
      DXGI_OUTPUT_DESC desc;
      candidate->GetDesc(&desc);
      if (!desc.AttachedToDesktop)
        continue;
      const bool match = deviceName_.empty()
                           ? index == outputIndex
                           : _stricmp(narrowName(desc.DeviceName).c_str(), deviceName_.c_str()) == 0;
      index++;
      if (match) {
        output = candidate;
        break;
      }
    }
    if (!output)
      adapter.Reset();
  }

  if (!output) {
    error_ = deviceName_.empty() ? "no desktop output with index " + std::to_string(outputIndex)
                                 : "no desktop output named " + deviceName_;
    return false;
  }

  DXGI_OUTPUT_DESC desc;
  output->GetDesc(&desc);
  if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY && desc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
    vlog.error("Rotated displays are not supported; the image will appear rotated");

  char name[64];
  WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, name, sizeof(name), nullptr, nullptr);
  outputName_ = name;
  origin_ = rfb::Point(desc.DesktopCoordinates.left, desc.DesktopCoordinates.top);

  static const D3D_FEATURE_LEVEL levels[] = {
    D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
  };
  hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                         levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device_, nullptr, &context_);
  if (FAILED(hr)) {
    error_ = hrString("D3D11CreateDevice", hr);
    return false;
  }

  hr = output.As(&output_);
  if (FAILED(hr)) {
    error_ = hrString("IDXGIOutput1", hr);
    return false;
  }

  return createDuplication();
}

bool DxgiCapture::createDuplication()
{
  dupl_.Reset();
  staging_.Reset();
  frameHeld_ = false;

  HRESULT hr = output_->DuplicateOutput(device_.Get(), &dupl_);
  if (FAILED(hr)) {
    if (hr == E_ACCESSDENIED)
      error_ = "DuplicateOutput: access denied (secure desktop such as UAC or the lock screen is active)";
    else if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
      error_ = "DuplicateOutput: too many applications are already duplicating this output";
    else if (hr == DXGI_ERROR_UNSUPPORTED)
      error_ = "DuplicateOutput: unsupported (is the server running in a remote/RDP session?)";
    else
      error_ = hrString("DuplicateOutput", hr);
    return false;
  }

  DXGI_OUTDUPL_DESC ddesc;
  dupl_->GetDesc(&ddesc);
  width_ = static_cast<int>(ddesc.ModeDesc.Width);
  height_ = static_cast<int>(ddesc.ModeDesc.Height);

  D3D11_TEXTURE2D_DESC td{};
  td.Width = ddesc.ModeDesc.Width;
  td.Height = ddesc.ModeDesc.Height;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_STAGING;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  hr = device_->CreateTexture2D(&td, nullptr, &staging_);
  if (FAILED(hr)) {
    error_ = hrString("CreateTexture2D(staging)", hr);
    dupl_.Reset();
    return false;
  }

  needFullFrame_ = true;
  gdiSeeded_ = false;
  vlog.info("Duplicating %s (%dx%d at %d,%d)", outputName_.c_str(), width_, height_, origin_.x, origin_.y);
  return true;
}

bool DxgiCapture::seedFromGdi(uint8_t *fb, int fbStride, CaptureUpdate &update)
{
  HDC screen = GetDC(nullptr);
  if (!screen)
    return false;
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = width_;
  bi.bmiHeader.biHeight = -height_; // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void *bits = nullptr;
  HBITMAP dib = mem ? CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
  bool ok = false;
  if (dib) {
    HGDIOBJ old = SelectObject(mem, dib);
    ok = BitBlt(mem, 0, 0, width_, height_, screen, origin_.x, origin_.y, SRCCOPY) != FALSE;
    GdiFlush();
    if (ok) {
      const auto *src = static_cast<const uint8_t *>(bits);
      const size_t rowBytes = static_cast<size_t>(width_) * 4;
      for (int y = 0; y < height_; y++)
        memcpy(fb + static_cast<size_t>(y) * fbStride * 4, src + y * rowBytes, rowBytes);
      update.changed.assign_union(rfb::Region(rfb::Rect(0, 0, width_, height_)));
      vlog.debug("No frame yet from %s; copied it through GDI", outputName_.c_str());
    }
    SelectObject(mem, old);
    DeleteObject(dib);
  }
  if (mem)
    DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return ok;
}

DxgiCapture::Result DxgiCapture::recover(unsigned timeoutMs)
{
  const unsigned long long now = nowMs();
  if (!recovery_.due(now)) {
    const unsigned long long wait = recovery_.remaining(now);
    Sleep(static_cast<DWORD>(wait < timeoutMs ? wait : timeoutMs));
    return Result::NoChange;
  }

  // A fresh factory, so adapters and outputs are enumerated as they are
  // now, not as they were when this capture started.
  if (initDxgi(outputIndex_)) {
    if (recovery_.failures() > 1)
      vlog.info("Desktop duplication of %s recovered", outputName_.c_str());
    return Result::Reinitialized;
  }
  releaseDxgi();

  // Duplication may be refused for good on this output (some virtual
  // adapters, a process on the wrong GPU of a hybrid laptop): after a few
  // attempts use GDI. Access denied means a secure desktop this process
  // cannot capture; GDI cannot either, so keep waiting for duplication.
  const bool denied = error_.find("access denied") != std::string::npos;
  if (!denied && recovery_.failures() >= 3 && initGdi(outputIndex_)) {
    vlog.info("%s; capturing through GDI instead", error_.c_str());
    recovery_.succeeded();
    return Result::Reinitialized;
  }

  recovery_.failed(now);
  if (worthLogging(recovery_.failures()))
    vlog.error("Cannot recover capture (attempt %u, next in %llu ms): %s", recovery_.failures(),
               static_cast<unsigned long long>(recovery_.remaining(now)), error_.c_str());
  Sleep(timeoutMs);
  return Result::NoChange;
}

DxgiCapture::Result DxgiCapture::acquire(unsigned timeoutMs, uint8_t *fb, int fbStride, CaptureUpdate &update)
{
  if (gdi_)
    return acquireGdi(timeoutMs, fb, fbStride, update);

  if (!dupl_)
    return recover(timeoutMs);

  if (frameHeld_) {
    dupl_->ReleaseFrame();
    frameHeld_ = false;
  }

  DXGI_OUTDUPL_FRAME_INFO info;
  ComPtr<IDXGIResource> resource;
  HRESULT hr = dupl_->AcquireNextFrame(timeoutMs, &info, &resource);

  if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
    // The duplication is alive.
    recovery_.succeeded();
    // A new duplication of an indirect display (a virtual monitor) gets no
    // frame until something on it redraws: an idle desktop stays black.
    // Copy the output once through GDI; needFullFrame_ stays set, so the
    // first real frame is still copied whole.
    if (needFullFrame_ && !gdiSeeded_ && seedFromGdi(fb, fbStride, update)) {
      gdiSeeded_ = true;
      return Result::Updated;
    }
    return Result::NoChange;
  }

  if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL ||
      hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
    // Mode change, desktop switch, fullscreen transition, or the output
    // moved to another adapter (a virtual monitor's render GPU changed).
    // The cached output and device may belong to the old adapter, and
    // duplicating them again loses access at once, so re-enumerate.
    // Consecutive losses without a frame in between back off.
    recovery_.failed(nowMs());
    if (worthLogging(recovery_.failures()))
      vlog.info("Desktop duplication of %s lost (HRESULT 0x%08lx, %u in a row); re-enumerating outputs",
                outputName_.c_str(), static_cast<unsigned long>(hr), recovery_.failures());
    releaseDxgi();
    return recover(timeoutMs);
  }

  if (FAILED(hr)) {
    error_ = hrString("AcquireNextFrame", hr);
    return Result::Failed;
  }

  frameHeld_ = true;
  recovery_.succeeded();
  bool updated = false;

  if (info.LastMouseUpdateTime.QuadPart != 0) {
    update.cursorPosChanged = true;
    update.cursorVisible = info.PointerPosition.Visible != FALSE;
    update.cursorPos = rfb::Point(info.PointerPosition.Position.x, info.PointerPosition.Position.y);
    updated = true;
  }

  if (info.PointerShapeBufferSize > 0) {
    if (pointerShape_.size() < info.PointerShapeBufferSize)
      pointerShape_.resize(info.PointerShapeBufferSize);
    readCursorShape(update);
    updated = true;
  }

  if (info.LastPresentTime.QuadPart == 0 && !needFullFrame_)
    return updated ? Result::Updated : Result::NoChange;

  ComPtr<ID3D11Texture2D> frame;
  hr = resource.As(&frame);
  if (FAILED(hr)) {
    error_ = hrString("frame texture", hr);
    return Result::Failed;
  }

  std::vector<RECT> copies;

  if (needFullFrame_) {
    RECT all{0, 0, width_, height_};
    copies.push_back(all);
    update.changed.assign_union(rfb::Region(rfb::Rect(0, 0, width_, height_)));
    needFullFrame_ = false;
  } else if (info.TotalMetadataBufferSize > 0) {
    if (metadata_.size() < info.TotalMetadataBufferSize)
      metadata_.resize(info.TotalMetadataBufferSize);

    UINT used = 0;
    auto *moves = reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT *>(metadata_.data());
    hr = dupl_->GetFrameMoveRects(static_cast<UINT>(metadata_.size()), moves, &used);
    if (FAILED(hr)) {
      error_ = hrString("GetFrameMoveRects", hr);
      return Result::Failed;
    }
    const UINT moveCount = used / sizeof(DXGI_OUTDUPL_MOVE_RECT);
    for (UINT i = 0; i < moveCount; i++) {
      const RECT &d = moves[i].DestinationRect;
      rfb::Rect dest(d.left, d.top, d.right, d.bottom);
      rfb::Point delta(d.left - moves[i].SourcePoint.x, d.top - moves[i].SourcePoint.y);
      update.moves.push_back({dest, delta});
      copies.push_back(d);
    }

    // Dirty rects follow the move rects in the same buffer
    auto *dirtyBase = metadata_.data() + used;
    const UINT dirtySpace = static_cast<UINT>(metadata_.size()) - used;
    auto *dirty = reinterpret_cast<RECT *>(dirtyBase);
    used = 0;
    hr = dupl_->GetFrameDirtyRects(dirtySpace, dirty, &used);
    if (FAILED(hr)) {
      error_ = hrString("GetFrameDirtyRects", hr);
      return Result::Failed;
    }
    const UINT dirtyCount = used / sizeof(RECT);
    for (UINT i = 0; i < dirtyCount; i++) {
      update.changed.assign_union(rfb::Region(rfb::Rect(dirty[i].left, dirty[i].top, dirty[i].right, dirty[i].bottom)));
      copies.push_back(dirty[i]);
    }
  }

  if (copies.empty())
    return updated ? Result::Updated : Result::NoChange;

  if (!copyRects(frame.Get(), copies, fb, fbStride))
    return Result::Failed;

  return Result::Updated;
}

bool DxgiCapture::copyRects(ID3D11Texture2D *frame, const std::vector<RECT> &rects, uint8_t *fb, int fbStride)
{
  for (const RECT &r : rects) {
    D3D11_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0,
                  static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
    context_->CopySubresourceRegion(staging_.Get(), 0, r.left, r.top, 0, frame, 0, &box);
  }

  D3D11_MAPPED_SUBRESOURCE mapped;
  HRESULT hr = context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr)) {
    error_ = hrString("Map(staging)", hr);
    return false;
  }

  const auto *src = static_cast<const uint8_t *>(mapped.pData);
  for (const RECT &r : rects) {
    const int left = std::max<LONG>(0, r.left), top = std::max<LONG>(0, r.top);
    const int right = std::min<LONG>(width_, r.right), bottom = std::min<LONG>(height_, r.bottom);
    if (right <= left || bottom <= top)
      continue;
    const size_t rowBytes = static_cast<size_t>(right - left) * 4;
    for (int y = top; y < bottom; y++) {
      memcpy(fb + (static_cast<size_t>(y) * fbStride + left) * 4,
             src + static_cast<size_t>(y) * mapped.RowPitch + static_cast<size_t>(left) * 4,
             rowBytes);
    }
  }

  context_->Unmap(staging_.Get(), 0);
  return true;
}

void DxgiCapture::readCursorShape(CaptureUpdate &update)
{
  UINT required = 0;
  DXGI_OUTDUPL_POINTER_SHAPE_INFO si;
  HRESULT hr = dupl_->GetFramePointerShape(static_cast<UINT>(pointerShape_.size()), pointerShape_.data(),
                                           &required, &si);
  if (FAILED(hr)) {
    vlog.debug("GetFramePointerShape failed (0x%08lx)", static_cast<unsigned long>(hr));
    return;
  }

  CursorShape &c = update.cursor;
  const uint8_t *buf = pointerShape_.data();

  switch (si.Type) {
  case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR: {
    c.width = si.Width;
    c.height = si.Height;
    c.rgba.resize(static_cast<size_t>(c.width) * c.height * 4);
    for (int y = 0; y < c.height; y++) {
      const uint8_t *in = buf + static_cast<size_t>(y) * si.Pitch;
      uint8_t *out = c.rgba.data() + static_cast<size_t>(y) * c.width * 4;
      for (int x = 0; x < c.width; x++, in += 4, out += 4) {
        out[0] = in[2];
        out[1] = in[1];
        out[2] = in[0];
        out[3] = in[3];
      }
    }
    break;
  }
  case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR: {
    // Alpha byte is a mask: 0 = opaque colour, 0xFF = XOR with the screen.
    // XOR cannot be expressed in RGBA; show XOR pixels with a non-zero
    // colour as opaque (typically the I-beam outline) and the rest as
    // transparent.
    c.width = si.Width;
    c.height = si.Height;
    c.rgba.resize(static_cast<size_t>(c.width) * c.height * 4);
    for (int y = 0; y < c.height; y++) {
      const uint8_t *in = buf + static_cast<size_t>(y) * si.Pitch;
      uint8_t *out = c.rgba.data() + static_cast<size_t>(y) * c.width * 4;
      for (int x = 0; x < c.width; x++, in += 4, out += 4) {
        const bool xorPixel = in[3] == 0xFF;
        const bool black = !in[0] && !in[1] && !in[2];
        out[0] = in[2];
        out[1] = in[1];
        out[2] = in[0];
        out[3] = (xorPixel && black) ? 0 : 255;
      }
    }
    break;
  }
  case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME: {
    // AND mask on top, XOR mask below; each 1 bpp.
    c.width = si.Width;
    c.height = si.Height / 2;
    c.rgba.resize(static_cast<size_t>(c.width) * c.height * 4);
    for (int y = 0; y < c.height; y++) {
      const uint8_t *andRow = buf + static_cast<size_t>(y) * si.Pitch;
      const uint8_t *xorRow = buf + static_cast<size_t>(y + c.height) * si.Pitch;
      uint8_t *out = c.rgba.data() + static_cast<size_t>(y) * c.width * 4;
      for (int x = 0; x < c.width; x++, out += 4) {
        const uint8_t bit = 0x80 >> (x % 8);
        const bool andBit = andRow[x / 8] & bit;
        const bool xorBit = xorRow[x / 8] & bit;
        if (andBit && !xorBit) {        // transparent
          out[0] = out[1] = out[2] = 0;
          out[3] = 0;
        } else if (!andBit) {           // opaque black or white
          out[0] = out[1] = out[2] = xorBit ? 255 : 0;
          out[3] = 255;
        } else {                        // inverted screen; draw black
          out[0] = out[1] = out[2] = 0;
          out[3] = 255;
        }
      }
    }
    break;
  }
  default:
    return;
  }

  c.hotX = si.HotSpot.x;
  c.hotY = si.HotSpot.y;
  update.cursorShapeChanged = true;
}
