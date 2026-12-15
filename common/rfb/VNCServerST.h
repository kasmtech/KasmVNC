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

// -=- VNCServerST.h

// Single-threaded VNCServer implementation

#ifndef __RFB_VNCSERVERST_H__
#define __RFB_VNCSERVERST_H__

#include <sys/time.h>

#include <network/Socket.h>
#include <rfb/Blacklist.h>
#include <rfb/ConnectionQuery.h>
#include <rfb/Cursor.h>
#include <rfb/EncCache.h>
#include <rfb/LogWriter.h>
#include <rfb/SDesktop.h>
#include <rfb/ScreenSet.h>
#include <rfb/Timer.h>
#include <rfb/VNCServer.h>
#include <rfb/encoders/EncoderProbe.h>
#include <functional>
#include <string>

namespace rfb {

  class VNCSConnectionST;
  class ComparingUpdateTracker;
  class ListConnInfo;
  class PixelBuffer;
  class KeyRemapper;

  class VNCServerST : public VNCServer,
                      public Timer::Callback,
                      public network::SocketServer {
  public:
    constexpr static int FIRST_SCREENSHOT_INTERVAL_MS = 5000;
    constexpr static int SCREENSHOT_INTERVAL_MS = 60000;
    constexpr static int STATS_INTERVAL_MS = 1000;
    constexpr static int RESIZE_SETTLE_INTERVAL_MS = 4000;
    // -=- Constructors

    //   Create a server exporting the supplied desktop.
    VNCServerST(const char* name_, SDesktop* desktop_, const video_encoders::EncoderProbe &encoder_probe);
    virtual ~VNCServerST();


    // Methods overridden from SocketServer

    // addSocket
    //   Causes the server to allocate an RFB-protocol management
    //   structure for the socket & initialise it.
    virtual void addSocket(network::Socket* sock, bool outgoing=false);

    // removeSocket
    //   Clean up any resources associated with the Socket
    virtual void removeSocket(network::Socket* sock);

    // getSockets() gets a list of sockets.  This can be used to generate an
    // fd_set for calling select().
    virtual void getSockets(std::list<network::Socket*>* sockets);

    // processSocketReadEvent
    //   Read more RFB data from the Socket.  If an error occurs during
    //   processing then shutdown() is called on the Socket, causing
    //   removeSocket() to be called by the caller at a later time.
    virtual void processSocketReadEvent(network::Socket* sock);

    // processSocketWriteEvent
    //   Flush pending data from the Socket on to the network.
    virtual void processSocketWriteEvent(network::Socket* sock);

    // checkTimeouts
    //   Returns the number of milliseconds left until the next idle timeout
    //   expires.  If any have already expired, the corresponding connections
    //   are closed.  Zero is returned if there is no idle timeout.
    virtual int checkTimeouts();


    // Methods overridden from VNCServer

    virtual void blockUpdates();
    virtual void unblockUpdates();
    virtual void setPixelBuffer(PixelBuffer* pb, const ScreenSet& layout);
    virtual void setPixelBuffer(PixelBuffer* pb);
    virtual void setScreenLayout(const ScreenSet& layout);
    virtual PixelBuffer* getPixelBuffer() const { if (DLPRegion.enabled && blackedpb) return blackedpb; else return pb; }
    virtual void announceClipboard(bool available);

    void announceTextInputFocus(bool focused, bool tapped, uint32_t touchId, const Rect &caret, const Rect &field);
    void announceTextInputFields(const std::vector<Rect> &fields);
    virtual void clearBinaryClipboardData();
    virtual void sendBinaryClipboardData(const char* mime, const unsigned char *data,
                                         const unsigned len);
    virtual void getBinaryClipboardData(const char *mime, const unsigned char **ptr,
                                        unsigned *len);
    virtual void add_changed(const Region &region);
    virtual void add_copied(const Region &dest, const Point &delta);
    virtual void setCursor(int width, int height, const Point& hotspot,
                           const rdr::U8* data, const bool resizing = false);
    virtual void setCursorPos(const Point& p, bool warped);
    virtual void setLEDState(unsigned state);

    virtual void bell();

    // - Close all currently-connected clients, by calling
    //   their close() method with the supplied reason.
    virtual void closeClients(const char* reason) {closeClients(reason, 0);}

    // VNCServerST-only methods

    // closeClients() closes all RFB sessions, except the specified one (if
    // any), and logs the specified reason for closure.
    void closeClients(const char* reason, network::Socket* sock);

    // Closes every client, telling those that support it that the server is
    // restarting and they should connect again.
    void closeClientsForReconnect(const char* reason);

    // Closes every client except 'except', telling those that support it
    // that another connection took over the session (they must not
    // reconnect, which would take it back).
    void closeClientsSuperseded(const char* reason, network::Socket* except);

    // Closes every authenticated client whose user name and address 'drop'
    // selects; returns how many it closed.
    unsigned closeClientsIf(const std::function<bool(const std::string& user,
                                                     const char* address)>& drop,
                            const char* reason);

    // getSConnection() gets the SConnection for a particular Socket.  If
    // the Socket is not recognised then null is returned.

    SConnection* getSConnection(network::Socket* sock);

    // getName() returns the name of this VNC Server.  NB: The value returned
    // is the server's internal buffer which may change after any other methods
    // are called - take a copy if necessary.
    const char* getName() const {return name.buf;}

    // setName() specifies the desktop name that the server should provide to
    // clients
    virtual void setName(const char* name_);

    // Approving connections (QueryConnect, YAML
    // user_session.concurrent_connections_prompt).
    //
    // queryConnection() is called when a connection has authenticated and
    // must be approved. It returns ACCEPT, REJECT (with 'reason' set) or
    // PENDING; after PENDING the connection is accepted or rejected later
    // through VNCSConnectionST::approveConnectionOrClose().
    //
    // By default the users already in the session decide in their browsers
    // (ConnectionQuery, message msgTypeConnectionQuery); the platform desktop
    // need not do anything. A desktop that wants to decide itself (e.g. a
    // native dialog on a console) may install a QueryConnectionHandler; it
    // then calls approveConnection() after returning PENDING. If REJECT is
    // returned, *reason may be set to a string that will be delete[]ed.
    // Neither Xvnc nor kasmvncserver.exe installs one.
    enum queryResult { ACCEPT, REJECT, PENDING };
    struct QueryConnectionHandler {
      virtual ~QueryConnectionHandler() = default;
      virtual queryResult queryConnection(network::Socket* sock,
                                          const char* userName,
                                          char** reason) = 0;
    };
    void setQueryConnectionHandler(QueryConnectionHandler* qch) {
      queryConnectionHandler = qch;
    }

    queryResult queryConnection(VNCSConnectionST* requester,
                                const char* userName, std::string& reason);

    // approveConnection() is called by an installed QueryConnectionHandler,
    // some time after queryConnection() has returned with PENDING, to accept
    // or reject the connection.  The accept argument should be true for
    // acceptance, or false for rejection, in which case a string reason may
    // also be given.
    void approveConnection(network::Socket* sock, bool accept,
                           const char* reason);

    // setBlacklist() is called to replace the VNCServerST's internal
    // Blacklist instance with another instance.  This allows a single
    // Blacklist to be shared by multiple VNCServerST instances.
    void setBlacklist(Blacklist* bl) {blHosts = bl ? bl : &blacklist;}

    // setKeyRemapper() replaces the VNCServerST's default key remapper.
    // NB: A null pointer is valid here.
    void setKeyRemapper(KeyRemapper* kr) { keyRemapper = kr; }

    void getConnInfo(ListConnInfo * listConn);
    void setConnStatus(ListConnInfo* listConn);

    bool getDisable() { return disableclients;};
    void setDisable(bool disable) { disableclients = disable;};

    void setAPIMessager(network::GetAPIMessager *msgr) { apimessager = msgr; }

    void handleClipboardAnnounce(VNCSConnectionST* client, bool available);
    void handleClipboardAnnounceBinary(VNCSConnectionST* client, const unsigned num,
                                       const char mimes[][32]);

    void refreshClients();
    void sendUnixRelayData(const char name[], const unsigned char *buf, const unsigned len);

    enum UserActionType {Join, Leave};
    void notifyUserAction(const VNCSConnectionST* newConnection, std::string& user_name, const UserActionType action_type);

    // Compute whether a pointer click/release at the given framebuffer
    // position should be suppressed by the DLP region policy.
    void getDLPRegionSkipFlags(const Point& pos,
                               bool& skipclick, bool& skiprelease) const;

  protected:

    friend class VNCSConnectionST;
    friend class WebRTCController;

    // Timer callbacks
    bool handleTimeout(Timer* t) override;

    // - Internal methods

    void startDesktop();
    void stopDesktop();

    static LogWriter connectionsLog;
    Blacklist blacklist;
    Blacklist* blHosts;

    SDesktop* desktop;
    bool desktopStarted;
    int blockCounter;
    PixelBuffer* pb;
    ManagedPixelBuffer *blackedpb;
    ScreenSet screenLayout;
    unsigned int ledState;

    CharArray name;

    std::list<VNCSConnectionST*> clients;
    VNCSConnectionST* pointerClient;
    VNCSConnectionST* clipboardClient;
    std::list<VNCSConnectionST*> clipboardRequestors;
    std::list<network::Socket*> closingSockets;

    static EncCache encCache;

    ComparingUpdateTracker* comparer;

    Point cursorPos;
    Cursor* cursor;
    RenderedCursor renderedCursor;
    bool renderedCursorInvalid;

    // - Check how many of the clients are authenticated.
    int authClientCount();

    bool needRenderedCursor();
    void startFrameClock();
    void stopFrameClock();
    int msToNextUpdate();
    void writeUpdate();
    void blackOut();
    Region getPendingRegion();
    const RenderedCursor* getRenderedCursor();

    std::vector<SessionInfo>  getSessionUsers();
    void updateSessionUsersList();

    void notifyScreenLayoutChange(VNCSConnectionST *requester);

    bool getComparerState();
    bool checkClientOwnerships();

    void updateWatermark();

    QueryConnectionHandler* queryConnectionHandler;
    // The browser prompt; see queryConnection().
    ConnectionQuery connectionQuery;
    // Who answered the prompt, for the audit record of the decision.
    std::string queryAnsweredBy;
    Timer queryTimer;
    KeyRemapper* keyRemapper;

    time_t lastUserInputTime;
    time_t lastDisconnectTime;
    time_t lastConnectionTime;

    bool disableclients;

    Timer frameTimer;
    Timer screenshotTimer;
    Timer statsTimer;

    int inotify_fd{-1};
#ifdef _WIN32
    // Change notification on the password file's directory (no inotify)
    void *passwdChangeHandle{nullptr};
    unsigned long long passwdWriteTime{0};
#endif

    network::GetAPIMessager *apimessager;

    rdr::U8 trackingFrameStats;
    char trackingClient[128];

    struct {
        bool enabled;
        int x1, y1, x2, y2;
        bool percents;
        rdr::U16 pcx1, pcy1, pcx2, pcy2;
    } DLPRegion;

    void translateDLPRegion(rdr::U16 &x1, rdr::U16 &y1, rdr::U16 &x2, rdr::U16 &y2) const;

    rdr::U32 clipboardId;

    void checkAPIMessages(network::GetAPIMessager *apimessager,
                          rdr::U8 &trackingFrameStats, char trackingClient[]);

    bool sendWatermark;
    const video_encoders::EncoderProbe &encoder_probe;
  };

};

#endif

