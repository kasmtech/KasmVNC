/* Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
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

// -=- SDisplayCorePolling.cxx

#include <rfb_win32/SDisplayCorePolling.h>
#include <rfb/ServerCore.h>
#include <rfb/LogWriter.h>
#include <rfb/util.h>

#include <intrin.h>

using namespace rfb;
using namespace rfb::win32;

static LogWriter vlog("SDisplayCorePolling");

const unsigned int SDisplayCorePolling::pollTimerId = 1;

SDisplayCorePolling::SDisplayCorePolling(SDisplay* d, UpdateTracker* ut, int pollInterval_)
  : MsgWindow(_T("rfb::win32::SDisplayCorePolling")),
    display(d),
    updateTracker(ut),
    pollTimer(getHandle(), pollTimerId) {
  pollInterval = 1000 / rfb::Server::frameRate;
  copyrect.setUpdateTracker(ut);
  pollTimer.start(pollInterval);
}

SDisplayCorePolling::~SDisplayCorePolling() {
}

LRESULT SDisplayCorePolling::processMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
  if (msg == WM_TIMER && wParam == pollTimerId) {
    SetEvent(display->getUpdateEvent());    
    return 0;
  }

  return MsgWindow::processMessage(msg, wParam, lParam);
}

void SDisplayCorePolling::setScreenRect(const Rect& screenRect_) {
  screenRect = screenRect_;
  SetEvent(display->getUpdateEvent());
}

void SDisplayCorePolling::flushUpdates() {
  //
  Region changed;
  Region copied;
  DeviceFrameBuffer* frameBuffer = display->getFrameBuffer();
  
  frameBuffer->extractFrame(changed, copied);
  updateTracker->add_changed(changed);
}
