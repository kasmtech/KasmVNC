/* Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
 * Copyright 2014-2017 Pierre Ossman for Cendio AB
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
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

 // -=- DeviceFrameBuffer.cxx
 //
 // The DeviceFrameBuffer class encapsulates the pixel data of the system
 // display.

#include <vector>
#include <rfb_win32/DeviceFrameBuffer.h>
#include <rfb_win32/DeviceContext.h>
#include <rfb_win32/IconInfo.h>
#include <rfb/VNCServer.h>
#include <rfb/LogWriter.h>

#include <intrin.h>

#include <os/w32tiger.h>

typedef enum _D3DKMT_SCHEDULINGPRIORITYCLASS
{
  D3DKMT_SCHEDULINGPRIORITYCLASS_IDLE = 0,
  D3DKMT_SCHEDULINGPRIORITYCLASS_BELOW_NORMAL = 1,
  D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL = 2,
  D3DKMT_SCHEDULINGPRIORITYCLASS_ABOVE_NORMAL = 3,
  D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH = 4,
  D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME = 5,
} D3DKMT_SCHEDULINGPRIORITYCLASS;

LONG(WINAPI* D3DKMTSetProcessSchedulingPriorityClass)(HANDLE processHandle, D3DKMT_SCHEDULINGPRIORITYCLASS mode);

using namespace rfb;
using namespace win32;

static LogWriter vlog("DeviceFrameBuffer");

HANDLE threadID = INVALID_HANDLE_VALUE;
HANDLE threadExitEvent = NULL;
CRITICAL_SECTION regionCS;
CRITICAL_SECTION pointerCS;
CRITICAL_SECTION frameCS;

HDC device;
ID3D11Device* d3dDevice = NULL;
ID3D11DeviceContext* d3dDeviceContext = NULL;
IDXGIOutputDuplication* dxgiOutputDuplication = NULL;
ID3D11Texture2D* frameTexture = NULL;
int screenWidth = 0;
int screenHeight = 0;
Region screenChangedRegions;
Region screenMovedRegions;
rdr::U8* screenData = 0;

int frameMetadataBufferSize = 0;
rdr::U8* frameMetadataBuffer = NULL;
DXGI_OUTDUPL_POINTER_SHAPE_INFO framePointerInfo = { 0 };
rdr::U32 framePointerBufferSize = 0;
rdr::U8* framePointerBuffer = 0;

long unsigned __stdcall grabDesktopFrames(void* data) {
  HRESULT result = 0;
  IDXGIResource* frameResource = 0;

  while (true) {
    // clean up resources
    if (WaitForSingleObject(threadExitEvent, 0) == WAIT_OBJECT_0) {
      if (frameTexture) {
        frameTexture->Release();
        frameTexture = NULL;
      }

      return 0;
    }

    // according to the docs, perfomance-wise it's best to release the previous frame
    // just before acquiring the new one
    if (frameResource) {
      dxgiOutputDuplication->ReleaseFrame();
      frameResource = NULL;
    }

    // acquire the next frame
    DXGI_OUTDUPL_FRAME_INFO frameInfo = { 0 };
    dxgiOutputDuplication->AcquireNextFrame(10, &frameInfo, &frameResource);

    // get the last frame's pointer if necessary
    if (
      frameInfo.LastMouseUpdateTime.QuadPart != 0 &&
      frameInfo.PointerShapeBufferSize != 0 &&
      frameInfo.PointerPosition.Visible
    ) {
      EnterCriticalSection(&pointerCS);
      rdr::U32 pointerBufferSize = 0;
      auto result = dxgiOutputDuplication->GetFramePointerShape(framePointerBufferSize, &framePointerBuffer[0], &pointerBufferSize, &framePointerInfo);
      LeaveCriticalSection(&pointerCS);
    }

    // no new screen changes, data still holds the last frame
    if (frameInfo.AccumulatedFrames == 0) {
        continue;
    }

    // access the screen GPU texture
    ID3D11Texture2D* screenTexture = 0;
    result = frameResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&screenTexture);
    if (result < 0) {
      continue;
    }

    // create a CPU accessible texture, if necessary
    if (!frameTexture) {
      D3D11_TEXTURE2D_DESC textureDescription = { 0 };
      screenTexture->GetDesc(&textureDescription);
      textureDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      textureDescription.Usage = D3D11_USAGE_STAGING;
      textureDescription.BindFlags = 0;
      textureDescription.MiscFlags = 0;
      d3dDevice->CreateTexture2D(&textureDescription, 0, &frameTexture);
    }

    // copy the GPU texture data to the CPU texture
    ID3D11DeviceContext* immediateContext = 0;
    d3dDevice->GetImmediateContext(&immediateContext);
    immediateContext->CopyResource(frameTexture, screenTexture);

    D3D11_MAPPED_SUBRESOURCE textureData = { 0 };
    d3dDeviceContext->Map(frameTexture, 0, D3D11_MAP_READ, 0, &textureData);

    EnterCriticalSection(&frameCS);

    for (int y = 0; y < screenHeight; y++) {
      memcpy(screenData + y * screenWidth * 4, (uint8_t*)textureData.pData + textureData.RowPitch * y, screenWidth * 4);
    }

    LeaveCriticalSection(&frameCS);
    d3dDeviceContext->Unmap(frameTexture, 0);

    // resize the frame metadata buffer, if necessary (unlikely)
    if (frameInfo.TotalMetadataBufferSize > frameMetadataBufferSize) {
        delete[] frameMetadataBuffer;
        frameMetadataBufferSize = frameInfo.TotalMetadataBufferSize;
        frameMetadataBuffer = new rdr::U8[frameMetadataBufferSize];
        memset(frameMetadataBuffer, 0, frameMetadataBufferSize);
    }

    // get changed regions
    auto dirtyRects = reinterpret_cast<RECT*>(frameMetadataBuffer);
    UINT dirtyRectsBufferSize = 0;
    dxgiOutputDuplication->GetFrameDirtyRects(frameMetadataBufferSize, dirtyRects, &dirtyRectsBufferSize);
    auto dirtyRectsSize = dirtyRectsBufferSize / sizeof(RECT);

    EnterCriticalSection(&regionCS);

    for (int i = 0; i < dirtyRectsSize; i++) {
        const RECT& rect = dirtyRects[i];
        screenChangedRegions.assign_union(Rect(rect.left, rect.top, rect.right, rect.bottom));
    }

    LeaveCriticalSection(&regionCS);
  }

  return 0;
}

// -=- DeviceFrameBuffer class
DeviceFrameBuffer::DeviceFrameBuffer(HDC device, const Rect& wRect)
{
    //
    HDESK desktop = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desktop) {
        throw Exception("OpenInputDesktop() failed!");
    }

    D3D_DRIVER_TYPE driverTypes[] = {
        D3D_DRIVER_TYPE_HARDWARE,
        D3D_DRIVER_TYPE_WARP
    };

    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_1
    };

    HRESULT result = 0;

    for (D3D_DRIVER_TYPE& driver : driverTypes) {
        D3D_FEATURE_LEVEL featureLevel;

        if ((result = D3D11CreateDevice(0, driver, 0, 0, featureLevels, ARRAYSIZE(featureLevels), D3D11_SDK_VERSION, &d3dDevice, &featureLevel, &d3dDeviceContext)) >= 0) {
            break;
        }
    }

    if (result < 0) {
        throw Exception("D3D11CreateDevice() failed!");
    }

    // Reduce GPU duplication latency since we have keyboard/mouse input to consider and
    // not only passive duplication (the default is to keep 3 GPU frames queued).
    IDXGIDevice1* dxgiDevice = 0;
    d3dDevice->QueryInterface(__uuidof(IDXGIDevice1), (void**)&dxgiDevice);
    dxgiDevice->SetMaximumFrameLatency(1);
    dxgiDevice->SetGPUThreadPriority(7);

    // Increase the process priority
    //
    // NOTE: This is an almost undocumented function that basically mimicks
    // the user changing the process priority using the task manager.
    //
    // TODO (Mariusz): Remove the dynamic loading in favor of using the Windows Driver SDK directly..
    HMODULE module = LoadLibrary("gdi32.dll");

    if (module) {
      (FARPROC&)D3DKMTSetProcessSchedulingPriorityClass = GetProcAddress(module, "D3DKMTSetProcessSchedulingPriorityClass");
    }

    if (D3DKMTSetProcessSchedulingPriorityClass) {
      D3DKMTSetProcessSchedulingPriorityClass(GetCurrentProcess(), D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME);
    }

    //
    IDXGIAdapter* dxgiAdapter = 0;

    result = dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&dxgiAdapter);

    dxgiDevice->Release();
    dxgiDevice = 0;

    if (result < 0) {
        throw Exception("dxgiDevice->GetParent() failed!");
    }

    //
    IDXGIOutput* dxgiOutput = 0;

    result = dxgiAdapter->EnumOutputs(0, &dxgiOutput);

    dxgiAdapter->Release();
    dxgiAdapter = 0;

    if (result < 0) {
        throw Exception("dxgiAdapter->EnumOutputs() failed!");
    }

    // get desktop size
    DXGI_OUTPUT_DESC outputDescription = { 0 };
    dxgiOutput->GetDesc(&outputDescription);

    SetProcessDPIAware();
    width_ = GetSystemMetrics(SM_CXSCREEN);
    height_ = GetSystemMetrics(SM_CYSCREEN);
    format.parse("rgb888");

    // request desktop duplication on the main monitor
    IDXGIOutput6* dxgiOutputImpl = 0;

    result = dxgiOutput->QueryInterface(__uuidof(IDXGIOutput6), (void**)&dxgiOutputImpl);

    dxgiOutput->Release();
    dxgiOutput = 0;

    if (result < 0) {
        throw Exception("dxgiOutput->QueryInterface() failed!");
    }

    result = dxgiOutputImpl->DuplicateOutput(d3dDevice, &dxgiOutputDuplication);

    dxgiOutputImpl->Release();
    dxgiOutputImpl = 0;

    if (result == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
        throw Exception("Too many desktop records active at once!");
    }

    if (result < 0) {
      throw Exception("dxgiOutputImpl->DuplicateOutput() failed!");
    }

    // prepare screen buffers
    screenWidth = width_;
    screenHeight = height_;
    data = new rdr::U8[width_ * height_ * 4];
    screenData = new rdr::U8[width_ * height_ * 4];
    memset(data, 0, width_ * height_ * 4);
    memset(screenData, 0, width_ * height_ * 4);
    stride = width_;

    // create a tentatively big buffer for the frame metadata
    // as well as the frame pointer buffers to avoid resizing
    frameMetadataBufferSize = 10 * 240;
    frameMetadataBuffer = new rdr::U8[frameMetadataBufferSize];
    memset(frameMetadataBuffer, 0, frameMetadataBufferSize);

    framePointerBufferSize = 256 * 1024;
    framePointerBuffer = new rdr::U8[framePointerBufferSize];
    pointerData = new rdr::U8[framePointerBufferSize];
    memset(framePointerBuffer, 0, framePointerBufferSize);
    memset(pointerData, 0, framePointerBufferSize);

    // start polling the screen on a separate thread
    InitializeCriticalSection(&regionCS);
    InitializeCriticalSection(&frameCS);
    InitializeCriticalSection(&pointerCS);
    threadExitEvent = CreateEvent(NULL, FALSE, 0, NULL);
    threadID = CreateThread(NULL, 0, grabDesktopFrames, this, 0, NULL);
}

DeviceFrameBuffer::~DeviceFrameBuffer() {
    SetEvent(threadExitEvent);
    WaitForSingleObject(threadID, INFINITE);
    DeleteCriticalSection(&regionCS);
    DeleteCriticalSection(&frameCS);
    DeleteCriticalSection(&pointerCS);

    if (dxgiOutputDuplication) {
        dxgiOutputDuplication->ReleaseFrame();
        dxgiOutputDuplication->Release();
    }

    if (d3dDeviceContext) {
        d3dDeviceContext->Release();
    }

    if (d3dDevice) {
        d3dDevice->Release();
    }
}

void
DeviceFrameBuffer::grabRect(const Rect &rect) {
}

void
DeviceFrameBuffer::grabRegion(const Region &rgn) {
}

void DeviceFrameBuffer::setCursor(HCURSOR hCursor, VNCServer* server) {
  EnterCriticalSection(&pointerCS);

  if (!framePointerInfo.Width || !framePointerInfo.Height) {
    LeaveCriticalSection(&pointerCS);
    return;
  }

  rfb::Point hotspot(framePointerInfo.HotSpot.x, framePointerInfo.HotSpot.y);
  LeaveCriticalSection(&pointerCS);

  auto width = 16;
  auto height = 16;
  memset(&pointerData[0], 0x000000FF, width * height * 4);
  server->setCursor(width, height, hotspot, &pointerData[0]);
}

void DeviceFrameBuffer::extractFrame(Region& changed, Region& copied) {
  EnterCriticalSection(&frameCS);
  memcpy(data, screenData, screenWidth * screenHeight * 4);
  LeaveCriticalSection(&frameCS);

  EnterCriticalSection(&regionCS);
  changed = screenChangedRegions;
  screenChangedRegions.clear();
  LeaveCriticalSection(&regionCS);
}