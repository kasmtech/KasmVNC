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
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

#include <rfb/ConnectionQuery.h>

#include <algorithm>
#include <chrono>

using namespace rfb;

namespace {
  uint64_t steadyMs()
  {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }
}

ConnectionQuery::ConnectionQuery(Decide decide_, Clock clock_)
  : decide(std::move(decide_)), clock(clock_ ? std::move(clock_) : Clock(steadyMs))
{
}

const char* ConnectionQuery::reasonText(CloseReason why)
{
  switch (why) {
  case CloseReason::Accepted:
    return "The connection was accepted by a user of the session";
  case CloseReason::Rejected:
    return "The connection was rejected by a user of the session";
  case CloseReason::TimedOut:
    return "No user of the session answered the connection request in time";
  case CloseReason::Withdrawn:
    return "The connection request was withdrawn";
  case CloseReason::NoAnswerer:
    return "No connected user is left to approve the connection";
  }
  return "The connection was rejected";
}

bool ConnectionQuery::asked(const Answerer* a) const
{
  return std::find(answerers.begin(), answerers.end(), a) != answerers.end();
}

ConnectionQuery::Result
ConnectionQuery::query(const void* requester_, const std::string& user,
                       const std::string& address, uint8_t flags,
                       unsigned timeoutMs, int othersConnected,
                       const std::vector<Answerer*>& candidates,
                       std::string& reason)
{
  reason.clear();

  // Nobody else is in the session: nobody to ask, nobody to protect.
  if (othersConnected <= 0)
    return Result::Accept;

  if (pending_) {
    reason = "Another connection is waiting for approval";
    return Result::Reject;
  }

  answerers.clear();
  for (Answerer* a : candidates) {
    if (a && !asked(a) && a->mayAnswerConnectionQuery())
      answerers.push_back(a);
  }
  if (answerers.empty()) {
    reason = "No connected user can approve the connection";
    return Result::Reject;
  }

  if (++nextId == 0)
    nextId = 1;
  pending_ = true;
  requester = requester_;
  req = Request{nextId, user, address, flags};
  if (timeoutMs == 0)
    timeoutMs = 1;
  deadline = clock() + timeoutMs;

  // A client whose send fails may report itself gone while we loop; that
  // must not decide the request before we return Pending.
  inQuery = true;
  const std::vector<Answerer*> ask = answerers;
  for (Answerer* a : ask) {
    if (asked(a))
      a->showConnectionQuery(req, timeoutMs);
  }
  inQuery = false;

  if (answerers.empty()) {
    pending_ = false;
    requester = nullptr;
    reason = reasonText(CloseReason::NoAnswerer);
    return Result::Reject;
  }
  return Result::Pending;
}

void ConnectionQuery::offer(Answerer* a)
{
  if (!pending_ || !a || asked(a) || !a->mayAnswerConnectionQuery())
    return;
  const int left = msUntilTimeout();
  if (left <= 0)
    return;
  answerers.push_back(a);
  a->showConnectionQuery(req, (uint32_t)left);
}

bool ConnectionQuery::answer(Answerer* from, uint32_t id, bool accept)
{
  if (!pending_ || id != req.id || !asked(from))
    return false;
  if (!from->mayAnswerConnectionQuery()) {
    answererGone(from);
    return false;
  }
  finish(accept ? CloseReason::Accepted : CloseReason::Rejected);
  return true;
}

void ConnectionQuery::answererGone(Answerer* a)
{
  if (!asked(a))
    return;
  answerers.erase(std::remove(answerers.begin(), answerers.end(), a),
                  answerers.end());
  if (pending_ && !inQuery && answerers.empty())
    finish(CloseReason::NoAnswerer);
}

void ConnectionQuery::requesterGone(const void* requester_)
{
  if (!pending_ || requester_ != requester)
    return;
  finish(CloseReason::Withdrawn);
}

void ConnectionQuery::checkTimeout()
{
  if (pending_ && clock() >= deadline)
    finish(CloseReason::TimedOut);
}

int ConnectionQuery::msUntilTimeout() const
{
  if (!pending_)
    return -1;
  const uint64_t now = clock();
  if (now >= deadline)
    return 0;
  const uint64_t left = deadline - now;
  return left > 0x7fffffff ? 0x7fffffff : (int)left;
}

void ConnectionQuery::finish(CloseReason why)
{
  // Clear first: the callbacks below may re-enter (a send failure closes
  // a client, the decision closes the requester).
  const std::vector<Answerer*> notify = std::move(answerers);
  answerers.clear();
  const void* who = requester;
  const uint32_t id = req.id;
  pending_ = false;
  requester = nullptr;
  deadline = 0;

  for (Answerer* a : notify) {
    a->closeConnectionQuery(id, why);
  }

  if (why == CloseReason::Withdrawn)
    return;
  const bool accept = why == CloseReason::Accepted;
  if (decide)
    decide(who, accept, accept ? nullptr : reasonText(why));
}
