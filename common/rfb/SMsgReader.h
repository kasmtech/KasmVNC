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
//
// SMsgReader - class for reading RFB messages on the server side
// (i.e. messages from client to server).
//

#ifndef __RFB_SMSGREADER_H__
#define __RFB_SMSGREADER_H__

#include <vector>

#include <rdr/types.h>

namespace rdr { class InStream; }

namespace rfb {
  class SMsgHandler;

  // All read methods are non-blocking: they return true once a complete
  // message (or step) has been processed, or false if more data is needed
  // first, in which case they must be called again once more data has
  // arrived. Partial progress is kept between calls, so a peer sending a
  // message slowly only delays its own connection.

  class SMsgReader {
  public:
    SMsgReader(SMsgHandler* handler, rdr::InStream* is);
    virtual ~SMsgReader() = default;

    bool readClientInit();

    // readMsg() reads a message, calling the handler as appropriate.
    bool readMsg();

    rdr::InStream* getInStream() { return is; }

  protected:
    bool readSetPixelFormat();
    bool readSetEncodings();
    bool readSetDesktopSize();
    bool readSetMaxVideoResolution();

    bool readFramebufferUpdateRequest();
    bool readEnableContinuousUpdates();

    bool readFence();

    bool readKeyEvent();
    bool readPointerEvent();
    bool readClientCutText();
    bool readRequestStats();
    bool readFrameStats();
    bool readNetworkStats();
    bool readSystemStats();
    bool readBinaryClipboard();
    bool readKeepAlive();

    bool readQEMUMessage();

    bool readWebRTCSignal();

    bool readLegacyUpgradeToUdp();
    bool readSubscribeUnixRelay();
    bool readUnixRelay();
    bool readVideoEncodersRequest();
    bool readDirectMouseEvent();
    bool readLatencyMeasurementRequest();
    bool readTouchEvent();
    bool readConnectionQueryReply();

    // Discards the rest of the current message without buffering it.
    bool skipMessage(size_t len);
    // Consumes up to "remaining" bytes, returning true once all are gone.
    bool skipBytes(size_t& remaining);
    // Appends to "payload" until it holds "total" bytes, without requiring
    // the whole payload to fit in the input stream's buffer.
    bool readPayload(std::vector<rdr::U8>& payload, size_t total);

    SMsgHandler* handler;
    rdr::InStream* is;

  private:
    enum MsgState {
      MSGSTATE_IDLE,     // waiting for a message type
      MSGSTATE_MESSAGE,  // reading the body of currentMsgType
      MSGSTATE_SKIP,     // discarding the rest of the current message
    };

    MsgState state;
    rdr::U8 currentMsgType;
    size_t skipRemaining;

    // Progress through a multi-step message (binary clipboard, unix relay)
    // that cannot be buffered in one go
    enum PayloadStage {
      PAYLOAD_HEADER,
      PAYLOAD_ENTRY_HEADER,
      PAYLOAD_ENTRY_DATA,
      PAYLOAD_ENTRY_SKIP,
    };

    PayloadStage payloadStage;
    std::vector<rdr::U8> payload;
    size_t payloadLen;

    rdr::U8 clipNum, clipIndex, clipValid;
    bool clipAllowed;
    rdr::U32 clipTotal;
    char clipMime[32];
    char clipMimes[255][32];

    char relayName[64];
  };
}
#endif
