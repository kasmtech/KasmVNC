/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "WinClipboard.h"

#include <string.h>
#include <stdlib.h>

#include <png.h>

#include <rfb/LogWriter.h>
#include <rfb/VNCServerST.h>

using namespace kasmwin;

static rfb::LogWriter vlog("WinClipboard");

namespace {

  // ---- text ------------------------------------------------------------

  std::string wideToUtf8LF(const wchar_t* w, size_t maxChars)
  {
    size_t n = wcsnlen(w, maxChars);
    std::wstring s;
    s.reserve(n);
    for (size_t i = 0; i < n; i++) {
      if (w[i] == L'\r' && i + 1 < n && w[i + 1] == L'\n')
        continue;
      s.push_back(w[i]);
    }
    if (s.empty())
      return std::string();
    int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(),
                                  NULL, 0, NULL, NULL);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], len,
                        NULL, NULL);
    return out;
  }

  std::wstring utf8ToWideCRLF(const unsigned char* data, unsigned len)
  {
    // Strip a trailing NUL if the client sent one.
    while (len && data[len - 1] == 0)
      len--;
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char*)data, (int)len,
                                NULL, 0);
    std::wstring w(n, L'\0');
    if (n)
      MultiByteToWideChar(CP_UTF8, 0, (const char*)data, (int)len, &w[0], n);
    std::wstring out;
    out.reserve(w.size() + w.size() / 16);
    for (size_t i = 0; i < w.size(); i++) {
      if (w[i] == L'\n' && (i == 0 || w[i - 1] != L'\r'))
        out.push_back(L'\r');
      out.push_back(w[i]);
    }
    return out;
  }

  // ---- CF_HTML ("HTML Format") ----------------------------------------

  long headerValue(const std::string& s, const char* key)
  {
    size_t p = s.find(key);
    if (p == std::string::npos)
      return -1;
    return strtol(s.c_str() + p + strlen(key), NULL, 10);
  }

  std::string htmlFromCfHtml(const char* data, size_t len)
  {
    std::string s(data, strnlen(data, len));
    long start = headerValue(s, "StartFragment:");
    long end = headerValue(s, "EndFragment:");
    if (start < 0 || end < start || (size_t)end > s.size()) {
      start = headerValue(s, "StartHTML:");
      end = headerValue(s, "EndHTML:");
    }
    if (start < 0 || end < start || (size_t)end > s.size())
      return std::string();
    return s.substr(start, end - start);
  }

  std::string cfHtmlFromHtml(const unsigned char* data, unsigned len)
  {
    while (len && data[len - 1] == 0)
      len--;
    static const char hdrFmt[] =
      "Version:0.9\r\nStartHTML:%010u\r\nEndHTML:%010u\r\n"
      "StartFragment:%010u\r\nEndFragment:%010u\r\n";
    static const char pre[] = "<html><body>\r\n<!--StartFragment-->";
    static const char post[] = "<!--EndFragment-->\r\n</body></html>";
    char hdr[160];
    unsigned hdrLen = (unsigned)snprintf(hdr, sizeof(hdr), hdrFmt, 0u, 0u, 0u, 0u);
    unsigned startHtml = hdrLen;
    unsigned startFrag = startHtml + (unsigned)strlen(pre);
    unsigned endFrag = startFrag + len;
    unsigned endHtml = endFrag + (unsigned)strlen(post);
    snprintf(hdr, sizeof(hdr), hdrFmt, startHtml, endHtml, startFrag, endFrag);
    std::string out(hdr);
    out += pre;
    out.append((const char*)data, len);
    out += post;
    return out;
  }

  // ---- images ----------------------------------------------------------

  bool encodePng(const std::vector<uint8_t>& rgba, int w, int h,
                 std::vector<uint8_t>& out)
  {
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    img.width = w;
    img.height = h;
    img.format = PNG_FORMAT_RGBA;
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(&img, NULL, &size, 0, rgba.data(), 0, NULL))
      return false;
    out.resize(size);
    if (!png_image_write_to_memory(&img, out.data(), &size, 0, rgba.data(), 0,
                                   NULL))
      return false;
    out.resize(size);
    return true;
  }

  bool decodePng(const unsigned char* data, unsigned len,
                 std::vector<uint8_t>& bgra, int* w, int* h)
  {
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, data, len))
      return false;
    img.format = PNG_FORMAT_BGRA;
    if (img.width > 16384 || img.height > 16384) {
      png_image_free(&img);
      return false;
    }
    bgra.resize(PNG_IMAGE_SIZE(img));
    if (!png_image_finish_read(&img, NULL, bgra.data(), 0, NULL))
      return false;
    *w = img.width;
    *h = img.height;
    return true;
  }

  // CF_DIB -> RGBA (top-down). Handles the common 24/32 bpp layouts.
  bool dibToRgba(const BITMAPINFOHEADER* bi, size_t size,
                 std::vector<uint8_t>& rgba, int* w, int* h)
  {
    if (size < sizeof(BITMAPINFOHEADER) || bi->biPlanes != 1)
      return false;
    if (bi->biBitCount != 24 && bi->biBitCount != 32)
      return false;
    if (bi->biCompression != BI_RGB && bi->biCompression != BI_BITFIELDS)
      return false;

    int width = bi->biWidth;
    int height = abs(bi->biHeight);
    bool bottomUp = bi->biHeight > 0;
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
      return false;

    size_t offset = bi->biSize;
    if (bi->biCompression == BI_BITFIELDS && bi->biSize == sizeof(BITMAPINFOHEADER))
      offset += 3 * sizeof(DWORD);
    offset += bi->biClrUsed * sizeof(RGBQUAD);

    size_t bpp = bi->biBitCount / 8;
    size_t stride = ((width * bi->biBitCount + 31) / 32) * 4;
    if (offset + stride * height > size)
      return false;

    const uint8_t* bits = (const uint8_t*)bi + offset;
    rgba.resize((size_t)width * height * 4);
    bool anyAlpha = false;
    for (int y = 0; y < height; y++) {
      const uint8_t* src = bits + stride * (bottomUp ? height - 1 - y : y);
      uint8_t* dst = &rgba[(size_t)y * width * 4];
      for (int x = 0; x < width; x++) {
        dst[0] = src[2];
        dst[1] = src[1];
        dst[2] = src[0];
        dst[3] = bpp == 4 ? src[3] : 255;
        if (bpp == 4 && src[3])
          anyAlpha = true;
        src += bpp;
        dst += 4;
      }
    }
    // Most 32bpp DIBs leave alpha at zero; treat those as opaque.
    if (bpp == 4 && !anyAlpha)
      for (size_t i = 3; i < rgba.size(); i += 4)
        rgba[i] = 255;
    *w = width;
    *h = height;
    return true;
  }

  HGLOBAL globalCopy(const void* data, size_t len)
  {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, len);
    if (!g)
      return NULL;
    void* p = GlobalLock(g);
    memcpy(p, data, len);
    GlobalUnlock(g);
    return g;
  }

  HGLOBAL dibFromBgra(const std::vector<uint8_t>& bgra, int w, int h)
  {
    size_t bytes = (size_t)w * h * 4;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bytes);
    if (!g)
      return NULL;
    BITMAPINFOHEADER* bi = (BITMAPINFOHEADER*)GlobalLock(g);
    memset(bi, 0, sizeof(*bi));
    bi->biSize = sizeof(*bi);
    bi->biWidth = w;
    bi->biHeight = h;   // bottom-up, the most compatible layout
    bi->biPlanes = 1;
    bi->biBitCount = 32;
    bi->biCompression = BI_RGB;
    uint8_t* dst = (uint8_t*)(bi + 1);
    for (int y = 0; y < h; y++)
      memcpy(dst + (size_t)(h - 1 - y) * w * 4, &bgra[(size_t)y * w * 4],
             (size_t)w * 4);
    GlobalUnlock(g);
    return g;
  }

  class ClipboardLock {
  public:
    ClipboardLock(bool ok) : ok(ok) {}
    ~ClipboardLock() { if (ok) CloseClipboard(); }
    bool ok;
  };
}

WinClipboard::WinClipboard(const char* allowedMimes)
  : hwnd(NULL), changed(false), event(NULL), ready(NULL), ownSequence(0)
{
  const char* p = allowedMimes ? allowedMimes : "";
  while (*p) {
    const char* e = strchr(p, ',');
    std::string m = e ? std::string(p, e) : std::string(p);
    if (!m.empty())
      mimes.push_back(m);
    if (!e)
      break;
    p = e + 1;
  }
  cfHtml = RegisterClipboardFormatW(L"HTML Format");
  cfPng = RegisterClipboardFormatW(L"PNG");
}

WinClipboard::~WinClipboard()
{
  stop();
}

bool WinClipboard::allowed(const char* mime) const
{
  if (!strcmp(mime, "text/plain"))
    return true;
  for (const std::string& m : mimes)
    if (m == mime)
      return true;
  return false;
}

bool WinClipboard::start()
{
  event = CreateEventW(NULL, FALSE, FALSE, NULL);
  ready = CreateEventW(NULL, TRUE, FALSE, NULL);
  thread = std::thread(&WinClipboard::threadMain, this);
  WaitForSingleObject(ready, 5000);
  if (!hwnd) {
    vlog.error("Clipboard monitor failed to start");
    return false;
  }
  // Treat whatever is on the clipboard at startup as new.
  changed = true;
  return true;
}

void WinClipboard::stop()
{
  if (thread.joinable()) {
    HWND w = hwnd;
    if (w)
      PostMessageW(w, WM_CLOSE, 0, 0);
    thread.join();
  }
  if (event) { CloseHandle(event); event = NULL; }
  if (ready) { CloseHandle(ready); ready = NULL; }
}

LRESULT CALLBACK WinClipboard::wndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
  WinClipboard* self = (WinClipboard*)GetWindowLongPtrW(w, GWLP_USERDATA);
  switch (msg) {
  case WM_CLIPBOARDUPDATE:
    if (self) {
      self->changed = true;
      SetEvent(self->event);
    }
    return 0;
  case WM_CLOSE:
    DestroyWindow(w);
    return 0;
  case WM_DESTROY:
    RemoveClipboardFormatListener(w);
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(w, msg, wp, lp);
}

void WinClipboard::threadMain()
{
  WNDCLASSW wc;
  memset(&wc, 0, sizeof(wc));
  wc.lpfnWndProc = wndProc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"KasmVNCClipboard";
  RegisterClassW(&wc);

  HWND w = CreateWindowExW(0, wc.lpszClassName, L"KasmVNC clipboard", 0,
                           0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
  if (w) {
    SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)this);
    if (!AddClipboardFormatListener(w)) {
      vlog.error("AddClipboardFormatListener failed: %lu", GetLastError());
      DestroyWindow(w);
      w = NULL;
    }
  }
  hwnd = w;
  SetEvent(ready);
  if (!w)
    return;

  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  hwnd = NULL;
}

bool WinClipboard::openClipboard()
{
  // Another process may hold it briefly.
  for (int i = 0; i < 10; i++) {
    if (OpenClipboard(hwnd))
      return true;
    Sleep(5);
  }
  vlog.debug("OpenClipboard failed: %lu", GetLastError());
  return false;
}

void WinClipboard::poll(rfb::VNCServerST* server)
{
  if (!changed.exchange(false))
    return;

  // Ignore the notification for our own write.
  if (GetClipboardSequenceNumber() == ownSequence)
    return;

  ClipboardLock lock(openClipboard());
  if (!lock.ok) {
    changed = true;   // retry on the next iteration
    return;
  }

  std::string text;
  std::string html;
  std::vector<uint8_t> png;

  if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
    if (const wchar_t* w = (const wchar_t*)GlobalLock(h)) {
      text = wideToUtf8LF(w, GlobalSize(h) / sizeof(wchar_t));
      GlobalUnlock(h);
    }
  }

  if (allowed("image/png")) {
    if (HANDLE h = GetClipboardData(cfPng)) {
      if (const uint8_t* p = (const uint8_t*)GlobalLock(h)) {
        png.assign(p, p + GlobalSize(h));
        GlobalUnlock(h);
      }
    } else if (HANDLE h = GetClipboardData(CF_DIB)) {
      if (const BITMAPINFOHEADER* bi = (const BITMAPINFOHEADER*)GlobalLock(h)) {
        std::vector<uint8_t> rgba;
        int w, ht;
        if (dibToRgba(bi, GlobalSize(h), rgba, &w, &ht))
          encodePng(rgba, w, ht, png);
        GlobalUnlock(h);
      }
    }
  }

  // Like the X11 path, skip HTML when an image is present (browsers put
  // both an <img> fragment and the bitmap on the clipboard).
  if (allowed("text/html") && png.empty()) {
    if (HANDLE h = GetClipboardData(cfHtml)) {
      if (const char* p = (const char*)GlobalLock(h)) {
        html = htmlFromCfHtml(p, GlobalSize(h));
        GlobalUnlock(h);
      }
    }
  }

  if (text.empty() && html.empty() && png.empty())
    return;

  server->clearBinaryClipboardData();
  if (!text.empty())
    server->sendBinaryClipboardData("text/plain",
                                    (const unsigned char*)text.data(),
                                    (unsigned)text.size());
  if (!html.empty())
    server->sendBinaryClipboardData("text/html",
                                    (const unsigned char*)html.data(),
                                    (unsigned)html.size());
  if (!png.empty())
    server->sendBinaryClipboardData("image/png", png.data(),
                                    (unsigned)png.size());
}

void WinClipboard::clientAnnounced(rfb::VNCServerST* server, unsigned num,
                                   const char mimes_[][32])
{
  if (!num)
    return;

  // The data arrives together with the announcement, so it can be
  // written immediately instead of through delayed rendering.
  bool haveAny = false;
  for (unsigned i = 0; i < num; i++)
    if (allowed(mimes_[i]))
      haveAny = true;
  if (!haveAny)
    return;

  ClipboardLock lock(openClipboard());
  if (!lock.ok)
    return;
  EmptyClipboard();

  const unsigned char* data;
  unsigned len;

  server->getBinaryClipboardData("text/plain", &data, &len);
  if (data && len) {
    std::wstring w = utf8ToWideCRLF(data, len);
    if (HGLOBAL g = globalCopy(w.c_str(), (w.size() + 1) * sizeof(wchar_t)))
      if (!SetClipboardData(CF_UNICODETEXT, g))
        GlobalFree(g);
  }

  if (allowed("text/html")) {
    server->getBinaryClipboardData("text/html", &data, &len);
    if (data && len) {
      std::string cf = cfHtmlFromHtml(data, len);
      if (HGLOBAL g = globalCopy(cf.c_str(), cf.size() + 1))
        if (!SetClipboardData(cfHtml, g))
          GlobalFree(g);
    }
  }

  if (allowed("image/png")) {
    server->getBinaryClipboardData("image/png", &data, &len);
    if (data && len) {
      if (HGLOBAL g = globalCopy(data, len))
        if (!SetClipboardData(cfPng, g))
          GlobalFree(g);
      // Also offer a bitmap for applications that do not read PNG.
      std::vector<uint8_t> bgra;
      int w, h;
      if (decodePng(data, len, bgra, &w, &h)) {
        if (HGLOBAL g = dibFromBgra(bgra, w, h))
          if (!SetClipboardData(CF_DIB, g))
            GlobalFree(g);
      }
    }
  }

  // CloseClipboard happens in ~ClipboardLock; the sequence number is
  // already final once the data has been set.
  ownSequence = GetClipboardSequenceNumber();
}
