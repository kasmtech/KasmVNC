/* Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
 * Copyright 2009-2016 Pierre Ossman for Cendio AB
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
// VNCSConnectionST is our derived class of SConnection for VNCServerST - there
// is one for each connected client.  We think of VNCSConnectionST as part of
// the VNCServerST implementation, so its methods are allowed full access to
// members of VNCServerST.
//

#ifndef __RFB_VNCSCONNECTIONST_H__
#define __RFB_VNCSCONNECTIONST_H__

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <rfb/webrtc/WebRTCController.h>
#include <network/Socket.h>
#include <rfb/Congestion.h>
#include <rfb/ConnectionQuery.h>
#include <rfb/EncodeManager.h>
#include <rfb/SConnection.h>
#include <rfb/Timer.h>
#include <rfb/msgTypes.h>
#include <rfb/unixRelayLimits.h>
#include <rfb/ViewOnly.h>

#include <rfb/encoders/EncoderProbe.h>
#include "kasmpasswd.h"

namespace rfb {
  class VNCServerST;

  class VNCSConnectionST : public SConnection,
                           public Timer::Callback,
                           public ConnectionQuery::Answerer,
                           private WebRTCHost {
  public:
    VNCSConnectionST(VNCServerST* server_, network::Socket* s, const video_encoders::EncoderProbe &encoder_probe, bool reverse);
    virtual ~VNCSConnectionST();

    // Methods called from VNCServerST.  None of these methods ever knowingly
    // throw an exception.

    // Unless otherwise stated, the SConnectionST may not be valid after any of
    // these methods are called, since they catch exceptions and may have
    // called close() which deletes the object.

    // init() must be called to initialise the protocol.  If it fails it
    // returns false, and close() will have been called.
    bool init();

    // close() shuts down the socket to the client and deletes the
    // SConnectionST object.
    void close(const char* reason);
    // Tells a client that supports it that the server restarts and it should
    // connect again (disconnect notice, reconnect flag), then closes.
    void closeForReconnect(const char* reason);
    // Tells a client that supports it that another connection took over the
    // session (disconnect notice, superseded flag), then closes.
    void closeSuperseded(const char* reason);

    // processMessages() processes incoming messages from the client, invoking
    // various callbacks as a result.  It continues to process messages until
    // reading might block.  shutdown() will be called on the connection's
    // Socket if an error occurs, via the close() call.
    void processMessages();

    // flushSocket() pushes any unwritten data on to the network.
    void flushSocket();

    // Called when the underlying pixelbuffer is resized or replaced.
    void pixelBufferChange();

    // Wrappers to make these methods "safe" for VNCServerST.
    void writeFramebufferUpdateOrClose();
    void screenLayoutChangeOrClose(rdr::U16 reason);
    void setCursorOrClose();
    void bellOrClose();
    void setDesktopNameOrClose(const char *name);
    void setLEDStateOrClose(unsigned int state);
    void announceClipboardOrClose(bool available);
    void announceTextInputFocusOrClose(bool focused, bool tapped, uint32_t touchId, const Rect &caret, const Rect &field);
    void announceTextInputFieldsOrClose(const std::vector<Rect> &fields);
    void clearBinaryClipboardData();
    void sendBinaryClipboardDataOrClose(const char* mime, const unsigned char *data,
                                        const unsigned len, const unsigned id);
    void getBinaryClipboardData(const char* mime, const unsigned char **data,
                                unsigned *len);

    // checkIdleTimeout() returns the number of milliseconds left until the
    // idle timeout expires.  If it has expired, the connection is closed and
    // zero is returned.  Zero is also returned if there is no idle timeout.
    int checkIdleTimeout();

    // The following methods never throw exceptions nor do they ever delete the
    // SConnectionST object.

    // getComparerState() returns if this client would like the framebuffer
    // comparer to be enabled.
    bool getComparerState();

    // renderedCursorChange() is called whenever the server-side rendered
    // cursor changes shape or position.  It ensures that the next update will
    // clean up the old rendered cursor and if necessary draw the new rendered
    // cursor.
    void renderedCursorChange();

    // cursorPositionChange() is called whenever the cursor has changed position by
    // the server.  If the client supports being informed about these changes then
    // it will arrange for the new cursor position to be sent to the client.
    void cursorPositionChange();

    // needRenderedCursor() returns true if this client needs the server-side
    // rendered cursor.  This may be because it does not support local cursor
    // or because the current cursor position has not been set by this client.
    bool needRenderedCursor();

    void recheckPerms() {
        needsPermCheck = true;
    }

    // Applies a pending permission recheck. Returns false if the connection was closed.
    bool applyPendingPermCheck();

    network::Socket* getSock() { return sock; }
    void add_changed(const Region& region) { updates.add_changed(region); }
    void add_changed_all();
    void add_copied(const Region& dest, const Point& delta) {
      updates.add_copied(dest, delta);
    }
    void add_copypassed(const std::vector<CopyPassRect> &in) {
      // If we're adding to a non-empty list, it means something
      // changed, and we have to convert the new list into changes.
      //
      // The new change might be a scroll, and just adding would break
      // the order!
      // (copies 1f, changes 1f, copies 2f, changes 2f -> copies, changes)
      //
      // However, it shouldn't happen, as we changed the caller to save
      // cpu on those frames. No point calculating scroll copies that wouldn't
      // be used. It should only happen if there's multiple clients, and one is
      // slow.

      if (copypassed.size()) {
        Region everything;
        for (std::vector<CopyPassRect>::const_iterator it = in.begin();
             it != in.end(); it++) {
          everything.assign_union(it->rect);
        }
        add_changed(everything);
        return;
      }

      copypassed = in;
    }

    bool has_copypassed() const {
      return copypassed.size() != 0;
    }

    const char* getPeerEndpoint() const {return peerEndpoint.buf;}

    // The peer's address without the websocket user/serial decoration.
    const char* auditPeer() const { return auditAddress.c_str(); }

    // ConnectionQuery::Answerer. This client may decide whether another
    // connection is let in when it is fully connected, its web client can
    // show the prompt, and its user owns the session or has write
    // permission with input currently allowed (not view-only).
    bool mayAnswerConnectionQuery() override;
    void showConnectionQuery(const ConnectionQuery::Request& req,
                             uint32_t remainingMs) override;
    void closeConnectionQuery(uint32_t id, ConnectionQuery::CloseReason why) override;

    // approveConnectionOrClose() is called some time after
    // VNCServerST::queryConnection() has returned with PENDING to accept or
    // reject the connection.  The accept argument should be true for
    // acceptance, or false for rejection, in which case a string reason may
    // also be given.

    void approveConnectionOrClose(bool accept, const char* reason);

    char* getStartTime();

    void setStatus(int status);
    int getStatus();

    void sendStats(const bool toClient = true) override;
    void sendNetworkStats() override;
    void sendSystemStats() override;
    void handleFrameStats(rdr::U32 all, rdr::U32 render) override;
    void keepAlive() override;
    void handleLatencyMeasurementRequest(uint32_t measurementId) override;

    bool is_owner() const {
      bool read, write, owner;
      if (getPerms(read, write, owner) && owner)
        return true;
      return false;
    }

    void setFrameTracking() {
      frameTracking = true;
    }

    EncodeManager::codecstats_t getJpegStats() const {
      return encodeManager.jpegstats;
    }

    EncodeManager::codecstats_t getWebpStats() const {
      return encodeManager.webpstats;
    }

    unsigned getEncodingTime() const {
      return encodeManager.getEncodingTime();
    }
    unsigned getScalingTime() const {
      return encodeManager.getScalingTime();
    }

    bool isSubscribedToUnixRelay(const char *name) const {
      unsigned i;
      for (i = 0; i < MAX_UNIX_RELAYS; i++) {
        if (!strcmp(unixRelaySubscriptions[i], name))
          return true;
      }
      return false;
    }

    virtual void sendUnixRelayData(const char name[], const unsigned char *buf,
                                   const unsigned len);

    bool sendWatermark() const;
    void watermarkWritten() override { pendingWatermark = false; }
    void requestWatermark() override { pendingWatermark = true; }

    const std::string& getUsername() const { return clientUsername; }
    void setUsername(const std::string& username) {
      clientUsername = username.empty() ? "" : username;
    }

    // Returns connection time
    time_t getConnectionTime() const { return connectionTime; }

    // Returns access rights
    AccessRights getAccessRights() const { return accessRights; }
  private:
    ConnParams &connParams() override;
    SMsgWriter *msgWriter() override;
    SConnection::stateEnum connState() override;
    const char *peerAddress() override;
    void disconnect(const char *reason) override;
    const ScreenSet &layout() override;
    Rect fullFrameRect() override;
    void markChanged(const Region &region) override;
    void sendFramebufferUpdate() override;
    void forceScreenKeyframe(uint8_t screenId) override;
    void setScreenMaxBitrate(uint8_t screenId, int bps) override;
    void resetEncoderZlib() override;
    network::ImageChannelStream *imageStream() override;
    void attachWrtcTransport(uint8_t screenId, network::WebRTCMediaTransport *t) override;
    bool hasWrtcTransport() const override { return anyWrtcTransport(); }
    WebRTCScreenMask takeCodecMismatch() override { return takeWrtcCodecMismatch(); }
    bool takeEncoderFailed() override { return takeWrtcEncoderFailed(); }

    // SConnection callbacks

    // These methods are invoked as callbacks from processMsg().  Note that
    // none of these methods should call any of the above methods which may
    // delete the SConnectionST object.

    // Connection timestamp when user was authenticated
    time_t connectionTime;


    virtual void authSuccess();
    virtual void queryConnection(const char* userName);
    virtual void clientInit(bool shared);
    virtual void setPixelFormat(const PixelFormat& pf);
    virtual void pointerEvent(const Point& pos, int buttonMask, const bool skipClick, const bool skipRelease, int scrollX, int scrollY);
    void directMouseEvent(int dx, int dy, int buttonMask, int scrollX, int scrollY) override;
    void touchEvent(int x, int y, int type, uint32_t id) override;
    void updatePointerClient(int button_mask);
    virtual void keyEvent(rdr::U32 keysym, rdr::U32 keycode, bool down);
    virtual void framebufferUpdateRequest(const Rect& r, bool incremental);
    virtual void setDesktopSize(int fb_width, int fb_height,
                                const ScreenSet& layout);
    virtual void fence(rdr::U32 flags, unsigned len, const char data[]);
    virtual void enableContinuousUpdates(bool enable,
                                         int x, int y, int w, int h);
    virtual void handleClipboardAnnounce(bool available);
    virtual void handleClipboardAnnounceBinary(const unsigned num, const char mimes[][32]);
    void clientClipboardRefused(const char* reason, rdr::U32 len) override;
    virtual void webrtcSignal(rdr::U8 kind, rdr::U8 screenId, const char *payload, size_t len) override;
    virtual void subscribeUnixRelay(const char *name);
    virtual void unixRelay(const char *name, const rdr::U8 *buf, const unsigned len);
      void videoEncodersRequest(std::vector<int32_t> const &encoders) override;
    virtual void supportsLocalCursor();
    virtual void supportsFence();
    virtual void supportsContinuousUpdates();
    virtual void supportsLEDState();
    void supportsDirectMouse() override;
    void supportsTouchEvents() override;
    void supportsConnectionQuery() override;
    void connectionQueryReply(rdr::U32 id, rdr::U8 decision) override;
    // Joins or leaves the clients asked about a pending connection after
    // this client's rights changed.
    void recheckConnectionQueryRights();

    bool isPointerEventValid();

    bool canChangeKasmSettings() const override {
        return mayControl &&
               (accessRights & (AccessPtrEvents | AccessKeyEvents)) ==
               (AccessPtrEvents | AccessKeyEvents);
    }

    bool canReceiveClipboard() const override;
    bool acceptsUnixRelay(const char *name) const override;

    // Timer callbacks
    virtual bool handleTimeout(Timer* t);

    // Internal methods

    bool isShiftPressed();

    bool getPerms(bool &read, bool &write, bool &owner) const;

    bool checkOwnerConn() const;

    // Congestion control
    void writeRTTPing();
    bool isCongested();

    // writeFramebufferUpdate() attempts to write a framebuffer update to the
    // client.

    void writeFramebufferUpdate();
    void writeNoDataUpdate();
    void writeDataUpdate();

    void writeBinaryClipboard();

    void screenLayoutChange(rdr::U16 reason);
    void setCursor();
    void setCursorPos();
    void setDesktopName(const char *name);
    void setLEDState(unsigned int state);
    void setSocketTimeouts();

    network::Socket* sock;
    CharArray peerEndpoint;
    bool reverseConnection;

    bool inProcessMessages;

    bool pendingSyncFence, syncFence;
    rdr::U32 fenceFlags;
    unsigned fenceDataLen;
    char *fenceData;

    Congestion congestion;
    Timer congestionTimer;
    Timer losslessTimer;
    Timer kbdLogTimer;
    Timer binclipTimer;

    VNCServerST* server;
    SimpleUpdateTracker updates;
    Region requested;
    bool updateRenderedCursor, removeRenderedCursor;
    Region damagedCursorRegion;
    bool continuousUpdates;
    Region cuRegion;
    EncodeManager encodeManager;

    std::map<rdr::U32, rdr::U32> pressedKeys;

    enum {
        BS_CPU_CLOSE,
        BS_CPU_SLOW,
        BS_NET_SLOW,
        BS_FRAME,

        BS_NUM
    };
    std::list<struct timeval> bstats[BS_NUM]; // Bottleneck stats
    rdr::U64 bstats_total[BS_NUM];
    struct timeval connStart;

    char user[USERNAME_LEN];
    char kasmpasswdpath[4096];
    bool needsPermCheck;

    // Permissions of a token-authenticated (WebAuthMethod jwt) websocket,
    // fixed for the life of the connection; such users need not exist in
    // the password file.
    bool tokenSession = false;
    bool tokenRead = false, tokenWrite = false, tokenOwner = false;
    // False for a view-only login (no write permission); every input,
    // clipboard, resize and takeover path checks it (rfb/ViewOnly.h).
    bool mayControl = false;

    time_t lastEventTime;
    time_t pointerEventTime;
    Point pointerEventPos;
    int pointerButtonMask = 0;
    std::set<uint32_t> activeTouchIds;
    bool clientHasCursor;
    struct timeval lastRealUpdate;
    struct timeval lastClipboardOp;
    struct timeval lastKeyEvent;

    AccessRights accessRights;

    CharArray closeReason;
    time_t startTime;

    // Security audit (network/audit.h): the client's address without the
    // internal socket suffix, and whether a "clipboard disabled" refusal
    // was already reported for this connection, per direction.
    std::string auditAddress;
    bool auditedSendDisabled = false, auditedAcceptDisabled = false;
    void auditClipboard(int direction, const char* reason, unsigned long long bytes);

    std::vector<CopyPassRect> copypassed;

    bool frameTracking;

    char unixRelaySubscriptions[MAX_UNIX_RELAYS][MAX_UNIX_RELAY_NAME_LEN] = {};
    bool complainedAboutNoViewRights;
    std::string clientUsername;

    bool pendingClientRefresh{false};
    bool pendingWatermark{false};
    uint32_t pendingLatencyMeasurementId{0};

    // Declared last so it is destroyed first; the dtor calls shutdown() while
    // the other members are still alive.
    WebRTCController webrtc;
  };
}
#endif
