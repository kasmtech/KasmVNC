/* Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
 * Copyright 2009-2014 Pierre Ossman for Cendio AB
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
#include <rdr/InStream.h>
#include <rdr/ZlibInStream.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>

#include <rfb/msgTypes.h>
#include <rfb/webrtc/webrtcTypes.h>
#include <rfb/qemuTypes.h>
#include <rfb/clipboardTypes.h>
#include <rfb/Exception.h>
#include <rfb/util.h>
#include <rfb/SMsgHandler.h>
#include <rfb/SMsgReader.h>
#include <rfb/Configuration.h>
#include <rfb/LogWriter.h>
#include <rfb/ServerCore.h>

using namespace rfb;

static LogWriter vlog("SMsgReader");

// Handlers get a valid pointer even for empty payloads
static const rdr::U8 emptyPayload = 0;

static const rdr::U8* payloadData(const std::vector<rdr::U8>& payload)
{
  return payload.empty() ? &emptyPayload : payload.data();
}

SMsgReader::SMsgReader(SMsgHandler* handler_, rdr::InStream* is_)
  : handler(handler_), is(is_), state(MSGSTATE_IDLE), currentMsgType(0),
    skipRemaining(0), payloadStage(PAYLOAD_HEADER), payloadLen(0),
    clipNum(0), clipIndex(0), clipValid(0), clipAllowed(false), clipTotal(0)
{
  clipMime[0] = '\0';
  relayName[0] = '\0';
}

bool SMsgReader::readClientInit()
{
  if (!is->hasData(1))
    return false;
  bool shared = is->readU8();
  handler->clientInit(shared);
  return true;
}

bool SMsgReader::readMsg()
{
  bool ret;

  if (state == MSGSTATE_SKIP) {
    if (!skipBytes(skipRemaining))
      return false;
    state = MSGSTATE_IDLE;
    return true;
  }

  if (state == MSGSTATE_IDLE) {
    if (!is->hasData(1))
      return false;

    currentMsgType = is->readU8();
    state = MSGSTATE_MESSAGE;
    payloadStage = PAYLOAD_HEADER;
  }

  switch (currentMsgType) {
  case msgTypeSetPixelFormat:
    ret = readSetPixelFormat();
    break;
  case msgTypeSetEncodings:
    ret = readSetEncodings();
    break;
  case msgTypeSetDesktopSize:
    ret = readSetDesktopSize();
    break;
  case msgTypeSetMaxVideoResolution:
    ret = readSetMaxVideoResolution();
    break;
  case msgTypeFramebufferUpdateRequest:
    ret = readFramebufferUpdateRequest();
    break;
  case msgTypeEnableContinuousUpdates:
    ret = readEnableContinuousUpdates();
    break;
  case msgTypeClientFence:
    ret = readFence();
    break;
  case msgTypeRequestStats:
    ret = readRequestStats();
    break;
  case msgTypeFrameStats:
    ret = readFrameStats();
    break;
  case msgTypeNetworkStats:
    ret = readNetworkStats();
    break;
  case msgTypeSystemStats:
    ret = readSystemStats();
    break;
  case msgTypeBinaryClipboard:
    ret = readBinaryClipboard();
    break;
  case msgTypeKeyEvent:
    ret = readKeyEvent();
    break;
  case msgTypePointerEvent:
    ret = readPointerEvent();
    break;
  case msgTypeClientCutText:
    ret = readClientCutText();
    break;
  case msgTypeQEMUClientMessage:
    ret = readQEMUMessage();
    break;
  case msgTypeWebRTCSignal:
    ret = readWebRTCSignal();
    break;
  case msgTypeLegacyUpgradeToUdp:
    ret = readLegacyUpgradeToUdp();
    break;
  case msgTypeSubscribeUnixRelay:
    ret = readSubscribeUnixRelay();
    break;
  case msgTypeUnixRelay:
    ret = readUnixRelay();
    break;
  case msgTypeVideoEncoders:
    ret = readVideoEncodersRequest();
    break;
  case msgTypeKeepAlive:
    ret = readKeepAlive();
    break;
  case msgTypeDirectMouseEvent:
    ret = readDirectMouseEvent();
    break;
  case msgTypeLatencyMeasurement:
    ret = readLatencyMeasurementRequest();
    break;
  case msgTypeTouchEvent:
    ret = readTouchEvent();
    break;
  case msgTypeConnectionQuery:
    ret = readConnectionQueryReply();
    break;
  default:
    vlog.error("unknown message type %d", currentMsgType);
    throw Exception("unknown message type");
  }

  // A reader may have switched us to skipping the rest of the message
  if (ret && state == MSGSTATE_MESSAGE)
    state = MSGSTATE_IDLE;

  return ret;
}

bool SMsgReader::skipBytes(size_t& remaining)
{
  while (remaining > 0) {
    if (!is->hasData(1))
      return false;
    size_t n = std::min(is->avail(), remaining);
    is->skip(n);
    remaining -= n;
  }
  return true;
}

bool SMsgReader::skipMessage(size_t len)
{
  skipRemaining = len;
  state = MSGSTATE_SKIP;
  if (!skipBytes(skipRemaining))
    return false;
  state = MSGSTATE_IDLE;
  return true;
}

bool SMsgReader::readPayload(std::vector<rdr::U8>& buf, size_t total)
{
  while (buf.size() < total) {
    if (!is->hasData(1))
      return false;
    size_t n = std::min(is->avail(), total - buf.size());
    const rdr::U8* data = is->getptr(n);
    buf.insert(buf.end(), data, data + n);
    is->setptr(n);
  }
  return true;
}

bool SMsgReader::readSetPixelFormat()
{
  if (!is->hasData(3 + 16))
    return false;
  is->skip(3);
  PixelFormat pf;
  pf.read(is);
  handler->setPixelFormat(pf);
  return true;
}

bool SMsgReader::readSetEncodings()
{
  if (!is->hasData(3))
    return false;

  is->setRestorePoint();

  is->skip(1);
  int nEncodings = is->readU16();

  if (!is->hasDataOrRestore(nEncodings * 4))
    return false;
  is->clearRestorePoint();

  rdr::S32Array encodings(nEncodings);
  for (int i = 0; i < nEncodings; i++)
    encodings.buf[i] = is->readU32();
  handler->setEncodings(nEncodings, encodings.buf);
  return true;
}

bool SMsgReader::readSetDesktopSize()
{
  int width, height;
  int screens, i;
  rdr::U32 id, flags;
  int sx, sy, sw, sh;
  ScreenSet layout;

  if (!is->hasData(7))
    return false;

  is->setRestorePoint();

  is->skip(1);

  width = is->readU16();
  height = is->readU16();

  screens = is->readU8();
  is->skip(1);

  if (!is->hasDataOrRestore(screens * 24))
    return false;
  is->clearRestorePoint();

  for (i = 0;i < screens;i++) {
    id = is->readU32();
    sx = is->readU16();
    sy = is->readU16();
    sw = is->readU16();
    sh = is->readU16();
    flags = is->readU32();

    layout.add_screen(Screen(id, sx, sy, sw, sh, flags));
  }

  handler->setDesktopSize(width, height, layout);
  return true;
}

bool SMsgReader::readSetMaxVideoResolution()
{
  unsigned int width, height;
  char tmp[16];

  if (!is->hasData(4))
    return false;

  width = is->readU16();
  height = is->readU16();

  if (!rfb::Server::ignoreClientSettingsKasm && handler->canChangeKasmSettings()) {
    sprintf(tmp, "%ux%u", width, height);
    rfb::Server::maxVideoResolution.setParam(tmp);
    vlog.debug("Client sent config param maxVideoResolution %ux%u, applied", width, height);
  } else {
    vlog.debug("Client sent config param maxVideoResolution %ux%u, ignored due to -IgnoreClientSettingsKasm/lacking perms", width, height);
  }
  return true;
}

bool SMsgReader::readFramebufferUpdateRequest()
{
  if (!is->hasData(9))
    return false;
  bool inc = is->readU8();
  int x = is->readU16();
  int y = is->readU16();
  int w = is->readU16();
  int h = is->readU16();
  handler->framebufferUpdateRequest(Rect(x, y, x+w, y+h), inc);
  return true;
}

bool SMsgReader::readEnableContinuousUpdates()
{
  bool enable;
  int x, y, w, h;

  if (!is->hasData(9))
    return false;

  enable = is->readU8();

  x = is->readU16();
  y = is->readU16();
  w = is->readU16();
  h = is->readU16();

  handler->enableContinuousUpdates(enable, x, y, w, h);
  return true;
}

bool SMsgReader::readFence()
{
  rdr::U32 flags;
  rdr::U8 len;
  char data[64];

  if (!is->hasData(8))
    return false;

  is->setRestorePoint();

  is->skip(3);

  flags = is->readU32();

  len = is->readU8();

  if (!is->hasDataOrRestore(len))
    return false;
  is->clearRestorePoint();

  if (len > sizeof(data)) {
    vlog.error("Ignoring fence with too large payload");
    is->skip(len);
    return true;
  }

  is->readBytes(data, len);

  handler->fence(flags, len, data);
  return true;
}

bool SMsgReader::readKeyEvent()
{
  if (!is->hasData(7))
    return false;
  bool down = is->readU8();
  is->skip(2);
  rdr::U32 key = is->readU32();
  handler->keyEvent(key, 0, down);
  return true;
}

bool SMsgReader::readPointerEvent()
{
  if (!is->hasData(10))
    return false;
  int mask = is->readU16();
  int x = is->readU16();
  int y = is->readU16();
  int scrollX = is->readS16();
  int scrollY = is->readS16();

  handler->pointerEvent(Point(x, y), mask, false, false, scrollX, scrollY);
  return true;
}


bool SMsgReader::readClientCutText()
{
  if (!is->hasData(3 + 4))
    return false;

  is->skip(3);
  rdr::U32 len = is->readU32();

  if (len & 0x80000000) {
    // Negative length means extended clipboard (widened to avoid -INT_MIN)
    const int64_t slen = -static_cast<int64_t>(static_cast<rdr::S32>(len));
    if (slen < 4)
      throw Exception("Invalid extended clipboard message");
    vlog.error("Client sent old cuttext msg, ignoring");
    return skipMessage(slen);
  }

  vlog.error("Client sent old cuttext msg, ignoring");
  return skipMessage(len);
}

bool SMsgReader::readBinaryClipboard()
{
  // The payload can be far larger than the input buffer, so each entry is
  // parsed separately and its data accumulated across calls.

  if (payloadStage == PAYLOAD_HEADER) {
    if (!is->hasData(1))
      return false;

    clipNum = is->readU8();
    clipIndex = 0;
    clipValid = 0;
    clipTotal = 0;

    clipAllowed = handler->canReceiveClipboard();
    if (clipAllowed)
      handler->clearBinaryClipboard();
    else
      vlog.info("Ignoring binary clipboard from client without clipboard permission");

    payloadStage = PAYLOAD_ENTRY_HEADER;
  }

  while (true) {
    if (payloadStage == PAYLOAD_ENTRY_HEADER) {
      if (clipIndex >= clipNum)
        break;

      if (!is->hasData(1))
        return false;

      is->setRestorePoint();

      const rdr::U8 mimelen = is->readU8();
      if (!is->hasDataOrRestore(mimelen + 4))
        return false;
      is->clearRestorePoint();

      if (mimelen > 32 - 1) {
        vlog.error("Mime too long (%u)", mimelen);
      }

      char mime[256];
      is->readBytes(mime, mimelen);
      mime[mimelen] = '\0';

      strncpy(clipMime, mime, sizeof(clipMime));
      clipMime[sizeof(clipMime) - 1] = '\0';
      memcpy(clipMimes[clipValid], clipMime, sizeof(clipMime));

      const rdr::U32 len = is->readU32();
      payloadLen = len;

      if (!clipAllowed) {
        skipRemaining = len;
        payloadStage = PAYLOAD_ENTRY_SKIP;
      } else if ((len > MAX_BINARY_CLIPBOARD_SIZE || clipTotal + len > MAX_BINARY_CLIPBOARD_SIZE) ||
          (Server::DLP_ClipAcceptMax && (len > static_cast<unsigned>(Server::DLP_ClipAcceptMax) ||
          clipTotal + len > static_cast<unsigned>(Server::DLP_ClipAcceptMax)))) {
        vlog.info("DLP: refused to receive binary clipboard, too large");
        handler->clientClipboardRefused("too large", len);
        skipRemaining = len;
        payloadStage = PAYLOAD_ENTRY_SKIP;
      } else {
        clipTotal += len;
        payload.clear();
        payloadStage = PAYLOAD_ENTRY_DATA;
      }
    }

    if (payloadStage == PAYLOAD_ENTRY_SKIP) {
      if (!skipBytes(skipRemaining))
        return false;
      clipIndex++;
      payloadStage = PAYLOAD_ENTRY_HEADER;
      continue;
    }

    if (payloadStage == PAYLOAD_ENTRY_DATA) {
      if (!readPayload(payload, payloadLen))
        return false;

      vlog.debug("Received binary clipboard, type %s, %u bytes", clipMime,
                 static_cast<unsigned>(payloadLen));

      handler->addBinaryClipboard(clipMime, payloadData(payload), payloadLen, 0);
      clipValid++;
      clipIndex++;
      payload.clear();
      payload.shrink_to_fit();
      payloadStage = PAYLOAD_ENTRY_HEADER;
    }
  }

  if (clipAllowed)
    handler->handleClipboardAnnounceBinary(clipValid, clipMimes);
  else if (clipNum)
    handler->clientClipboardRefused("disabled", 0);
  return true;
}

bool SMsgReader::readRequestStats()
{
  if (!is->hasData(3))
    return false;
  is->skip(3);
  handler->sendStats();
  return true;
}

bool SMsgReader::readFrameStats()
{
  if (!is->hasData(3 + 4 + 4))
    return false;
  is->skip(3);
  rdr::U32 all = is->readU32();
  rdr::U32 render = is->readU32();
  handler->handleFrameStats(all, render);
  return true;
}

bool SMsgReader::readNetworkStats() {
  if (!is->hasData(3))
    return false;
  is->skip(3);
  handler->sendNetworkStats();
  return true;
}

bool SMsgReader::readSystemStats() {
  if (!is->hasData(3))
    return false;
  is->skip(3);
  handler->sendSystemStats();
  return true;
}

bool SMsgReader::readKeepAlive()
{
  handler->keepAlive();
  return true;
}

bool SMsgReader::readQEMUMessage()
{
  if (!is->hasData(1))
    return false;

  is->setRestorePoint();

  int subType = is->readU8();
  switch (subType) {
  case qemuExtendedKeyEvent:
    break;
  default:
    is->clearRestorePoint();
    throw Exception("unknown QEMU submessage type %d", subType);
  }

  if (!is->hasDataOrRestore(2 + 4 + 4))
    return false;
  is->clearRestorePoint();

  bool down = is->readU16();
  rdr::U32 keysym = is->readU32();
  rdr::U32 keycode = is->readU32();
  if (!keycode) {
    vlog.error("Key event without keycode - ignoring");
    return true;
  }
  handler->keyEvent(keysym, keycode, down);
  return true;
}

bool SMsgReader::readWebRTCSignal() {
    if (!is->hasData(1 + 1 + 2))
        return false;

    is->setRestorePoint();

    rdr::U8 kind = is->readU8();
    rdr::U8 screenId = is->readU8();
    rdr::U16 len = is->readU16();

    if (len > MAX_WEBRTC_SIGNAL_BYTES) {
        is->clearRestorePoint();
        vlog.error("WebRTC signal length %u exceeds %zu-byte cap", (unsigned) len, MAX_WEBRTC_SIGNAL_BYTES);
        throw rdr::Exception("WebRTC signal too large");
    }

    if (!is->hasDataOrRestore(len))
        return false;
    is->clearRestorePoint();

    std::vector<char> buf(len);
    if (len)
        is->readBytes(buf.data(), len);
    const char *payload = len ? buf.data() : "";
    handler->webrtcSignal(kind, screenId, payload, len);
    return true;
}

bool SMsgReader::readLegacyUpgradeToUdp()
{
  if (!is->hasData(2))
    return false;

  const rdr::U16 len = is->readU16();

  static bool warned = false;
  if (!warned) {
    warned = true;
    vlog.info("Ignoring legacy WebUDP upgrade request from client: "
              "WebUDP has been removed (use WebRTC)");
  }

  return skipMessage(len);
}

bool SMsgReader::readSubscribeUnixRelay()
{
  if (!is->hasData(1))
    return false;

  is->setRestorePoint();

  const rdr::U8 namelen = is->readU8();

  if (!is->hasDataOrRestore(namelen))
    return false;
  is->clearRestorePoint();

  char name[64];
  if (namelen >= sizeof(name)) {
    vlog.error("Ignoring subscribe with too large name");
    is->skip(namelen);
    return true;
  }
  is->readBytes(name, namelen);
  name[namelen] = '\0';

  handler->subscribeUnixRelay(name);
  return true;
}

bool SMsgReader::readUnixRelay()
{
  static const size_t maxRelayData = 1024 * 1024;

  if (payloadStage == PAYLOAD_HEADER) {
    if (!is->hasData(1))
      return false;

    is->setRestorePoint();

    const rdr::U8 namelen = is->readU8();

    if (namelen >= sizeof(relayName)) {
      if (!is->hasDataOrRestore(namelen))
        return false;
      is->clearRestorePoint();
      vlog.error("Ignoring relay packet with too large name");
      // Only the name is skipped: the rest is parsed as the next message,
      // as it always has been
      is->skip(namelen);
      return true;
    }

    if (!is->hasDataOrRestore(namelen + 4))
      return false;
    is->clearRestorePoint();

    is->readBytes(relayName, namelen);
    relayName[namelen] = '\0';

    const rdr::U32 len = is->readU32();
    if (len >= maxRelayData) {
      vlog.error("Ignoring relay packet with too large data");
      return skipMessage(len);
    }

    if (!handler->acceptsUnixRelay(relayName)) {
      vlog.info("Ignoring relay packet for unsubscribed channel %s", relayName);
      return skipMessage(len);
    }

    payloadLen = len;
    payload.clear();
    payloadStage = PAYLOAD_ENTRY_DATA;
  }

  if (!readPayload(payload, payloadLen))
    return false;

  handler->unixRelay(relayName, payloadData(payload), payloadLen);
  payload.clear();
  payload.shrink_to_fit();
  return true;
}

bool SMsgReader::readVideoEncodersRequest() {
    if (!is->hasData(1))
        return false;

    is->setRestorePoint();

    const auto len = is->readU8();

    if (!is->hasDataOrRestore(len * 4))
        return false;
    is->clearRestorePoint();

    std::vector<int32_t> buf(len);

    for (int i = 0; i < len; ++i)
        buf[i] = is->readU32();

    handler->videoEncodersRequest(buf);
    return true;
}

bool SMsgReader::readDirectMouseEvent()
{
  // Wire format (9 bytes after the type byte):
  //   byte 0:   VNC button mask. Button N uses bit N-1, so the common buttons
  //             are bit 0=left, bit 1=middle, bit 2=right.
  //   bytes 1-2: dx (int16 BE)
  //   bytes 3-4: dy (int16 BE)
  //   bytes 5-6: scroll dx (int16 BE)
  //   bytes 7-8: scroll dy (int16 BE)
  if (!is->hasData(9))
    return false;

  int buttonMask = is->readU8();
  int dx = is->readS16();
  int dy = is->readS16();
  int scrollX = is->readS16();
  int scrollY = is->readS16();

  handler->directMouseEvent(dx, dy, buttonMask, scrollX, scrollY);
  return true;
}

// U8 decision (0 reject, 1 accept), U16 pad, U32 id
bool SMsgReader::readConnectionQueryReply()
{
  if (!is->hasData(1 + 2 + 4))
    return false;
  const rdr::U8 decision = is->readU8();
  is->skip(2);
  const rdr::U32 id = is->readU32();
  handler->connectionQueryReply(id, decision);
  return true;
}

bool SMsgReader::readLatencyMeasurementRequest() {
    if (!is->hasData(3 + 4))
        return false;
    is->skip(3);
    const uint32_t measurementId = is->readU32();
    handler->handleLatencyMeasurementRequest(measurementId);
    return true;
}

bool SMsgReader::readTouchEvent() {
    if (!is->hasData(1 + 4 + 2 + 2))
        return false;
    const int type = is->readU8();
    const uint32_t id = is->readU32();
    const int x = is->readS16();
    const int y = is->readS16();
    vlog.debug("readTouchEvent: type=%d id=%u x=%d y=%d", type, id, x, y);
    handler->touchEvent(x, y, type, id);
    return true;
}
