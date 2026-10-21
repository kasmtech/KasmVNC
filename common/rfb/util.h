/* Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
 * Copyright 2011-2019 Pierre Ossman for Cendio AB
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
// util.h - miscellaneous useful bits
//

#ifndef __RFB_UTIL_H__
#define __RFB_UTIL_H__

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <climits>
#include <cstring>
#include <chrono>
#include <string>
#include <vector>

struct timeval;

#ifdef __GNUC__
#  define __printf_attr(a, b) __attribute__((__format__ (__printf__, a, b)))
#else
#  define __printf_attr(a, b)
#endif // __GNUC__

#ifndef __unused_attr
#  define __unused_attr __attribute((__unused__))
#endif

namespace rfb {

  // -=- Class to handle cleanup of arrays of characters
  class CharArray {
  public:
    CharArray() : buf(0) {}
    CharArray(char* str) : buf(str) {} // note: assumes ownership
    CharArray(size_t len) {
      buf = new char[len]();
    }
    ~CharArray() {
      delete [] buf;
    }
    void format(const char *fmt, ...) __printf_attr(2, 3);
    // Get the buffer pointer & clear it (i.e. caller takes ownership)
    char* takeBuf() {char* tmp = buf; buf = 0; return tmp;}
    void replaceBuf(char* b) {delete [] buf; buf = b;}
    char* buf;
  private:
    CharArray(const CharArray&);
    CharArray& operator=(const CharArray&);
  };

  struct SessionInfo {
    std::string userName;
    time_t connectionTime;
    std::string userAgent;
    bool touch;
    std::string device;  // "desktop", "phone" or "tablet" from the client; empty if not sent
    int dpr;             // devicePixelRatio in hundredths; 0 if not sent
    std::string theme;   // "light" or "dark" from the client; empty if not sent
    SessionInfo(const std::string& name, const time_t& time,
                const std::string& ua = "", bool touch_ = false,
                const std::string& device_ = "", int dpr_ = 0,
                const std::string& theme_ = "")
    {
      userName = name;
      connectionTime = time;
      userAgent = ua;
      touch = touch_;
      device = device_;
      dpr = dpr_;
      theme = theme_;
    }

    };

  char* strDup(const char* s);
  void strFree(char* s);
  void strFree(wchar_t* s);

  // Returns true if split successful.  Returns false otherwise.
  // ALWAYS *copies* first part of string to out1 buffer.
  // If limiter not found, leaves out2 alone (null) and just copies to out1.
  // If out1 or out2 non-zero, calls strFree and zeroes them.
  // If fromEnd is true, splits at end of string rather than beginning.
  // Either out1 or out2 may be null, in which case the split will not return
  // that part of the string.  Obviously, setting both to 0 is not useful...
  bool strSplit(const char* src, const char limiter, char** out1, char** out2, bool fromEnd=false);

  // Returns true if src contains c
  bool strContains(const char* src, char c);

  // Copies src to dest, up to specified length-1, and guarantees termination
  void strCopy(char* dest, const char* src, int destlen);

  // Makes sure line endings are in a certain format

  char* convertLF(const char* src, size_t bytes = (size_t)-1);
  char* convertCRLF(const char* src, size_t bytes = (size_t)-1);

  // Convertions between various Unicode formats. The returned strings are
  // always null terminated and must be freed using strFree().

  size_t ucs4ToUTF8(unsigned src, char* dst);
  size_t utf8ToUCS4(const char* src, size_t max, unsigned* dst);

  size_t ucs4ToUTF16(unsigned src, wchar_t* dst);
  size_t utf16ToUCS4(const wchar_t* src, size_t max, unsigned* dst);

  char* latin1ToUTF8(const char* src, size_t bytes = (size_t)-1);
  char* utf8ToLatin1(const char* src, size_t bytes = (size_t)-1);

  char* utf16ToUTF8(const wchar_t* src, size_t units = (size_t)-1);
  wchar_t* utf8ToUTF16(const char* src, size_t bytes = (size_t)-1);

  // HELPER functions for timeout handling

  // soonestTimeout() is a function to help work out the soonest of several
  //   timeouts.
  inline void soonestTimeout(int* timeout, int newTimeout) {
    if (newTimeout && (!*timeout || newTimeout < *timeout))
      *timeout = newTimeout;
  }

  // secsToMillis() turns seconds into milliseconds, capping the value so it
  //   can't wrap round and become -ve
  inline int secsToMillis(int secs) {
    return (secs < 0 || secs > (INT_MAX/1000) ? INT_MAX : secs * 1000);
  }

  template<typename T>
  concept TimeType = std::is_same_v<T, timeval> || std::is_same_v<T, timespec>;

  // Returns time elapsed between two moments in milliseconds.
  template <TimeType T>
  unsigned msBetween(const T *first,
                     const T *second);

  // Returns time elapsed between two moments in microseconds.
  template <TimeType T>
  uint64_t usBetween(const T *first,
                     const T *second);

  // Returns time elapsed since the given moment in milliseconds.
  template <TimeType T>
  unsigned msSince(const T *then);

  // Returns time elapsed since the given moment in microseconds
  template <TimeType T>
  uint64_t usSince(const T *then);

  /**
   * Calculates the number of milliseconds elapsed since a given starting point.
   *
   * @param start The starting time point of type `std::chrono::high_resolution_clock::time_point`.
   *
   * @return The elapsed time in milliseconds as an unsigned 64-bit integer.
   */
  uint64_t elapsedMs(std::chrono::high_resolution_clock::time_point start);

  // Returns true if first happened before seconds
  bool isBefore(const struct timeval *first,
                const struct timeval *second);

  size_t siPrefix(long long value, const char *unit,
                  char *buffer, size_t maxlen, int precision=6);
  size_t iecPrefix(long long value, const char *unit,
                   char *buffer, size_t maxlen, int precision=6);

  std::string get_default_name(const std::string& str);
  std::string formatUsersToJson(const std::vector<SessionInfo> & users);

}

// Some platforms (e.g. Windows) include max() and min() macros in their
// standard headers, but they are also standard C++ template functions, so some
// C++ headers will undefine them.  So we steer clear of the names min and max
// and define __rfbmin and __rfbmax instead.

#ifndef __rfbmax
#define __rfbmax(a,b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef __rfbmin
#define __rfbmin(a,b) (((a) < (b)) ? (a) : (b))
#endif

#define STOPWATCH_END_US(name, result)                      \
    const auto result = usSince(&name)

#define STOPWATCH_END_MS(name, result)                      \
    const auto result = msSince(&name)

#define STOPWATCH_PRINT_US(log, name)                       \
    do {                                                    \
        STOPWATCH_END_US(name, name##_end);                 \
        log.debug("Time " #name ": %lu us", name##_end);    \
    } while (0)

#define STOPWATCH_PRINT_MS(log, name)                       \
    do {                                                    \
        STOPWATCH_END_MS(name, name##_end);                 \
        log.debug("Time " #name ": %u ms", name##_end);     \
    } while (0)

#define STOPWATCH_PRINT_MSG_US(log, name, msg)              \
    do {                                                    \
        STOPWATCH_END_US(name, name##_end);                 \
        log.debug("%s: %u us", msg, name##_end);            \
    } while (0)

#define STOPWATCH_PRINT_MSG_MS(log, name, msg)              \
    do {                                                    \
        STOPWATCH_END_MS(name, name##_end);                 \
        log.debug("%s: %u ms", msg, name##_end);            \
    } while (0)

#define COARSE_STOPWATCH(name)                              \
    timespec name{};                                        \
    clock_gettime(CLOCK_MONOTONIC_COARSE, &name)

#define COARSE_STOPWATCH_PRINT_MS(log, name)                STOPWATCH_PRINT_MS(log, name)

#define MONOTONIC_STOPWATCH(name)                           \
    timespec name{};                                        \
    clock_gettime(CLOCK_MONOTONIC, &name)

#define MONOTONIC_STOPWATCH_PRINT_US(log, name)             STOPWATCH_PRINT_US(log, name)

#define MONOTONIC_STOPWATCH_PRINT_MS(log, name)             STOPWATCH_PRINT_MS(log, name)

#define MONOTONIC_STOPWATCH_PRINT_MSG_US(log, name, msg)    STOPWATCH_PRINT_MSG_US(log, name, msg)

#define MONOTONIC_STOPWATCH_PRINT_MSG_MS(log, name, msg)    STOPWATCH_PRINT_MSG_MS(log, name, msg)

#define TIMEOFDAY_STOPWATCH(name)                           \
    timeval name{};                                         \
    gettimeofday(&name, nullptr)

#define TIMEOFDAY_STOPWATCH_PRINT_MS(log, name)             STOPWATCH_PRINT_MS(log, name)

#define TRACE_STOPWATCH(name)                               COARSE_STOPWATCH(name)

#define TRACE_STOPWATCH_PRINT_MS(log, name)                 COARSE_STOPWATCH_PRINT_MS(log, name)

#define TRACE_STOPWATCH_END_MS(name, result)                STOPWATCH_END_MS(name, result)

#ifndef NDEBUG
#define DEBUG_STOPWATCH(name)                               MONOTONIC_STOPWATCH(name)
#else
#define DEBUG_STOPWATCH(name)
#endif

#ifndef NDEBUG
#define DEBUG_STOPWATCH_PRINT_US(log, name)                 MONOTONIC_STOPWATCH_PRINT_US(log, name)

#define DEBUG_STOPWATCH_PRINT_MS(log, name)                 MONOTONIC_STOPWATCH_PRINT_MS(log, name)

#define DEBUG_STOPWATCH_PRINT_MSG_US(log, name, msg)        MONOTONIC_STOPWATCH_PRINT_MSG_US(log, name, msg)

#define DEBUG_STOPWATCH_PRINT_MSG_MS(log, name, msg)        MONOTONIC_STOPWATCH_PRINT_MSG_MS(log, name, msg)
#else
#define DEBUG_STOPWATCH_PRINT_US(log, name)

#define DEBUG_STOPWATCH_PRINT_MS(log, name)

#define DEBUG_STOPWATCH_PRINT_MSG_US(log, name, msg)

#define DEBUG_STOPWATCH_PRINT_MSG_MS(log, name, msg)
#endif

#endif

