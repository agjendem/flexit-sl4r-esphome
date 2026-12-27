// SPDX-License-Identifier: MIT
// No ESPHome dependency - reusable on its own. See LICENSE.
#pragma once

// Pure protocol logic: no ESPHome, no hardware, no I/O.
//
// Everything here is arithmetic on bytes, which makes it the part of the
// integration that can be tested on a development machine against recorded
// captures - see tests/. It is also, not coincidentally, the part where the
// mistakes have been: a checksum window off by one byte, a "16-bit counter"
// that was two independent bytes, and a fan level read as a number when it is
// two nibbles. Keep this file free of dependencies so the tests stay cheap to
// run, and put anything with real logic in it rather than in the component.
//
// See PROTOCOL.md for how every offset and constant below was derived.

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace esphome::flexit_sl4r {

// --- Frame structure ---
//   C3 b1 b2 b3 b4 TYPE b6 LEN [LEN data bytes] CK1 CK2
// The checksum window is [5 .. 8+LEN). C3 b1..b4 is the master's poll,
// `C3 <node> 00 <ck1> <ck2>`, and it carries a checksum of its own. Length +
// frame checksum is NOT enough to find frames: see FrameAssembler.
static constexpr uint8_t FRAME_START = 0xC3;
static constexpr uint8_t POLL_LENGTH = 5;           // C3 + node + 00 + the poll's own checksum
static constexpr uint8_t FRAME_HEADER_LENGTH = 8;   // C3 + 4 address bytes + TYPE + b6 + LEN
static constexpr uint8_t FRAME_LEN_OFFSET = 7;
static constexpr uint8_t FRAME_CHECKSUM_START = 5;  // the checksum covers from TYPE onwards
static constexpr uint8_t FRAME_MAX_PAYLOAD = 64;    // largest observed is 30

static constexpr uint8_t STATUS_DATA_LENGTH = 22;  // data bytes in the status telegram
static constexpr uint8_t STATUS_RAW_LENGTH = 25;   // data + 2 checksum + 1 unused

// --- Frame types ---
static constexpr uint8_t TYPE_IDLE = 0xC0;    // "nothing to report" - the reply we send ourselves
static constexpr uint8_t TYPE_STATUS = 0xC1;  // with LEN=22 this is the status telegram
static constexpr uint8_t TYPE_FLOAT = 0xC2;   // IEEE754 floats (live measurements)
static constexpr uint8_t TYPE_INT = 0xC6;     // 16-bit integers: parameter tables + clock storage
static constexpr uint8_t TYPE_PARAM = 0xC7;   // IEEE754 float parameters/limits

// --- Checksum ---
// Fletcher-style running pair, both bytes modulo 256. Reimplemented from
// Vongraven's Arduino sketch and verified numerically against captured frames
// rather than copied.
inline std::pair<uint8_t, uint8_t> checksum(const uint8_t *data, size_t len) {
  uint16_t sum1 = 0;
  uint16_t sum2 = 0;
  for (size_t i = 0; i < len; i++) {
    sum1 = static_cast<uint16_t>((sum1 + data[i]) & 0xFF);
    sum2 = static_cast<uint16_t>((sum2 + sum1) & 0xFF);
  }
  return {static_cast<uint8_t>(sum1), static_cast<uint8_t>(sum2)};
}

// True if `frame` is a complete, checksum-valid frame. `len` is the whole
// buffer including the C3 header and both checksum bytes.
//
// The off-by-one that cost the most: the window starts at TYPE (offset 5), not
// at the start of the frame. Reading it wrong still parses most frames, and
// fails every write.
inline bool frame_checksum_ok(const uint8_t *frame, size_t len) {
  if (len < FRAME_HEADER_LENGTH + 2u)
    return false;
  const size_t payload = frame[FRAME_LEN_OFFSET];
  const size_t data_end = FRAME_HEADER_LENGTH + payload;
  if (data_end + 2u > len)
    return false;
  const auto [s1, s2] = checksum(frame + FRAME_CHECKSUM_START, data_end - FRAME_CHECKSUM_START);
  return s1 == frame[data_end] && s2 == frame[data_end + 1];
}

// Total length of the frame starting at `frame`, or 0 if the buffer is too
// short to tell. Does not validate the checksum.
inline size_t frame_total_length(const uint8_t *frame, size_t len) {
  if (len < FRAME_LEN_OFFSET + 1u)
    return 0;
  return FRAME_HEADER_LENGTH + static_cast<size_t>(frame[FRAME_LEN_OFFSET]) + 2u;
}

// True if `data` starts with a genuine poll. The checksum is deterministic, so
// this is exact: for node 4 it is `C3 04 00 C7 51` and nothing else.
inline bool poll_header_ok(const uint8_t *data, size_t len) {
  if (len < POLL_LENGTH || data[0] != FRAME_START || data[2] != 0x00)
    return false;
  const auto [s1, s2] = checksum(data, 3);
  return s1 == data[3] && s2 == data[4];
}

// The poll addresses the CS50 is known to use: itself and the four panel slots.
inline bool poll_node_known(uint8_t node) { return node >= 1 && node <= 5; }

// --- Frame assembly ---
// Turns the byte stream into frames, where a frame is a poll and the reply that
// followed it.
//
// Two rules, and the absence of both was a bug that shipped until 2026-12-27:
//
//   1. A poll nobody answers is followed directly by the next poll. `C3` is not
//      a frame type, so a C3 where TYPE belongs starts a NEW frame. Reading the
//      two polls as one ten-byte frame (LEN = 0, and the second poll's own
//      checksum fits!) swallows the header of the reply behind them, and that
//      reply is lost. It cost about 2 % of everything the CS50 sent.
//   2. The five bytes from C3 must be a genuine poll. With its header swallowed,
//      the search for the next C3 ran through the orphaned reply's PAYLOAD, and
//      any C3 in there was taken for a header: 6.1 and 24.4 degrees as a float
//      (`33 33 C3 40` / `33 33 C3 41`), or the hour counter whenever its low
//      byte is C3. What followed was often zeros or a real poll, both of which
//      pass the frame checksum. That is where "node 0x41" came from.
class FrameAssembler {
 public:
  enum class Event : uint8_t {
    NONE,             // nothing complete yet
    FRAME,            // frame() is a complete, checksum-valid frame
    UNANSWERED_POLL,  // frame() is a five-byte poll that got no reply
    DISCARDED,        // bytes thrown away: not a poll, bad length or bad checksum
  };

  Event feed(uint8_t byte) {
    if (this->buffer_.empty() && byte != FRAME_START)
      return Event::NONE;
    this->buffer_.push_back(byte);
    const size_t size = this->buffer_.size();

    if (size < POLL_LENGTH)
      return Event::NONE;

    if (size == POLL_LENGTH) {
      if (poll_header_ok(this->buffer_.data(), size))
        return Event::NONE;
      // Not a header. A real one may start among the bytes already collected,
      // so continue from the next C3 rather than throwing all five away.
      size_t next = 1;
      while (next < size && this->buffer_[next] != FRAME_START)
        next++;
      this->buffer_.erase(this->buffer_.begin(), this->buffer_.begin() + static_cast<std::ptrdiff_t>(next));
      return Event::DISCARDED;
    }

    if (size == POLL_LENGTH + 1u && byte == FRAME_START) {
      this->frame_.assign(this->buffer_.begin(), this->buffer_.begin() + POLL_LENGTH);
      this->buffer_.assign(1, FRAME_START);
      return Event::UNANSWERED_POLL;
    }

    if (size < FRAME_HEADER_LENGTH)
      return Event::NONE;
    if (this->buffer_[FRAME_LEN_OFFSET] > FRAME_MAX_PAYLOAD) {
      this->buffer_.clear();
      return Event::DISCARDED;
    }
    if (size < frame_total_length(this->buffer_.data(), size))
      return Event::NONE;

    const bool ok = frame_checksum_ok(this->buffer_.data(), size);
    if (ok)
      this->frame_ = this->buffer_;
    this->buffer_.clear();
    return ok ? Event::FRAME : Event::DISCARDED;
  }

  // Forget the frame in progress - used when the poll was for us, since we do
  // not hear our own reply.
  void reset() { this->buffer_.clear(); }

  // True while a frame is under way, i.e. the bus is not in a gap.
  bool collecting() const { return !this->buffer_.empty(); }
  // What the last FRAME or UNANSWERED_POLL consists of.
  const std::vector<uint8_t> &frame() const { return this->frame_; }

 private:
  std::vector<uint8_t> buffer_;
  std::vector<uint8_t> frame_;
};

// --- Status telegram field helpers ---

// payload[5] is TWO NIBBLES, not a number:
//   high = the level the unit is running now
//   low  = the level it returns to when boost ends
// 0x11/0x22/0x33 = normal, 0x31 = boost (running 3, will fall back to 1).
// The original reading divided by 17, which rejects 0x31 outright and would
// have given 2 for it had it not.
inline uint8_t fan_level_running(uint8_t raw) { return static_cast<uint8_t>(raw >> 4); }
inline uint8_t fan_level_return(uint8_t raw) { return static_cast<uint8_t>(raw & 0x0F); }
inline bool fan_level_valid(uint8_t raw) {
  const uint8_t r = fan_level_running(raw), b = fan_level_return(raw);
  return r >= 1 && r <= 3 && b >= 1 && b <= 3;
}

// The nibbles disagreeing is NOT the same thing as boost, and treating it as
// such was a bug this integration shipped. See PROTOCOL.md section 5.8: on
// 2026-08-21 the byte sat at 0x12 - a level BELOW the fallback level - for
// forty minutes while [6] bit0 said plainly that no boost was running. Use
// this to ask "are the two nibbles the same", nothing more.
inline bool fan_level_nibbles_disagree(uint8_t raw) { return fan_level_running(raw) != fan_level_return(raw); }

// high < low: the unit is holding a level change it accepted but has not
// carried out. In command form the byte is (from, to) - see PROTOCOL.md
// section 7.3 - and a stalled change leaves that shape sitting in the status
// telegram. Boost is the opposite ordering, high > low.
inline bool fan_level_change_pending(uint8_t raw) { return fan_level_running(raw) < fan_level_return(raw); }

// --- payload[2]: fan relay feedback ---
// Two one-hot groups, each naming the tap a fan is wired to right now:
//   bits 7/6/5 = SUPPLY fan on tap 1/2/3
//   bits 4/3/2 = EXTRACT fan on tap 1/2/3
// (bit1 = the afterheater is drawing power, bit0 = the rotor is turning.)
// Returns 0 for an empty group or one with several bits set - neither is a tap
// the unit can physically be on, and a transformer-tapped fan is on exactly
// one.
inline uint8_t relay_group_level(uint8_t group) {
  switch (group & 0x07) {
    case 0x04:
      return 1;
    case 0x02:
      return 2;
    case 0x01:
      return 3;
    default:
      return 0;
  }
}
inline uint8_t fan_relay_supply_level(uint8_t status2) { return relay_group_level(static_cast<uint8_t>(status2 >> 5)); }
inline uint8_t fan_relay_extract_level(uint8_t status2) { return relay_group_level(static_cast<uint8_t>(status2 >> 2)); }

// Both fans belong on the SAME tap: balanced ventilation is the whole point of
// the unit, and running the supply and extract fans at different speeds leaves
// the house permanently over- or under-pressurised.
//
// This is deliberately read from [2] and not from [5]. During a genuine boost
// the two relay groups AGREE - both read tap 3 - while [5]'s nibbles disagree
// (0x31). [2] is relay feedback: it reports where the fans actually are, so it
// separates "boosting" from "out of balance", which [5] cannot.
//
// Returns true only when both groups decode, so an all-zero telegram during
// start-up is not mistaken for a fault.
inline bool fan_relays_balanced(uint8_t status2) {
  const uint8_t s = fan_relay_supply_level(status2);
  return s != 0 && s == fan_relay_extract_level(status2);
}
inline bool fan_relays_known(uint8_t status2) {
  return fan_relay_supply_level(status2) != 0 && fan_relay_extract_level(status2) != 0;
}

// payload[6] carries two independent bits. Three earlier readings of this byte
// were wrong; these two are settled by controlled experiment.
static constexpr uint8_t STATUS_BOOST_ACTIVE = 0x01;
static constexpr uint8_t STATUS_AFTERHEAT_ENABLED = 0x80;

// The authority on whether boost is running. The unit says so itself here, and
// this bit has been settled by controlled experiment; the [5] nibbles have
// not, and disagree with it in at least one real state (PROTOCOL.md 5.8).
inline bool status_boost_active(uint8_t status6) { return (status6 & STATUS_BOOST_ACTIVE) != 0; }

// --- Boost command (register 0x14) ---
// data[1] carries status byte [15] with only its LOW NIBBLE changed: 3 asks for
// boost, 0 cancels. The high nibble is mirrored because we do not know what it
// means - writing a guess there is exactly the class of mistake that switched
// the afterheater off three times.
inline uint8_t boost_command_flags(uint8_t status15, bool on) {
  return static_cast<uint8_t>((status15 & 0xF0) | (on ? 0x03 : 0x00));
}

// --- 0xC6 parameter words ---
// Big endian, unlike the little-endian floats. `00 19` is 25, not 6400.
inline uint16_t param_word(const uint8_t *data, size_t index) {
  return static_cast<uint16_t>((data[index * 2] << 8) | data[index * 2 + 1]);
}
inline uint8_t param_word_high(const uint8_t *data, size_t index) { return data[index * 2]; }
inline uint8_t param_word_low(const uint8_t *data, size_t index) { return data[index * 2 + 1]; }
// Number of 16-bit words a 0xC6 frame carries, given its LEN byte (2 bytes of
// bank/register precede the words).
inline size_t param_word_count(uint8_t len_byte) { return len_byte < 2 ? 0 : (len_byte - 2u) / 2u; }

// --- Boost timing ---
// The CS50 times NOTHING. A boost started at the panel is ended by the PANEL
// (CI 50), which counts its own presses - 30, 60 or 90 minutes - and sends the
// cancel itself. A boost started from the bus runs until someone cancels it:
// measured 36 minutes with the panel silent (2026-08-16), and 7.5 hours on
// 2026-11-14, when the deadline we kept for it did not survive. So the rule is:
//
//   1. Every boost we can see has a deadline. One we did not start - a panel
//      boost, or one we lost track of, e.g. across our own reboot - gets a
//      backstop longer than the panel's longest boost, so the panel still ends
//      its own boosts and the backstop only catches one that never ends.
//   2. A status telegram without boost ends the boost - EXCEPT while our own
//      request is outstanding. Our command waits for our poll slot, so the
//      telegrams in between still show the old state; reading those as "over"
//      disarmed the deadline before the boost had even started.
//   3. A cancel is not done until the status telegram says so. Unconfirmed, it
//      is sent again: quickly a few times, then slowly for as long as it takes.
//
// Kept here as a pure class so the policy can be tested on the host - see
// tests/test_protocol.cpp. The component feeds it events stamped with millis()
// and acts on what poll() returns. Every comparison is on a difference, so the
// 49-day millis() wrap is harmless.

// How long a boost we started may run - the same as one panel press (measured
// 30 min 24 s).
static constexpr uint32_t BOOST_PERIOD_MS = 30UL * 60UL * 1000UL;

// Deadline for a boost we did not start. Three panel presses run ~91 minutes at
// the measured clock drift, so 95 leaves the panel to end every boost it
// started itself.
static constexpr uint32_t BOOST_BACKSTOP_MS = 95UL * 60UL * 1000UL;

// How long to wait for a boost request to take effect before reporting that it
// did not. The CS50 normally acts within a second (0.8 s measured), so five is
// generous. It matters because a request made within roughly three minutes of a
// previous boost ending is discarded in silence - see PROTOCOL.md §5.5.
static constexpr uint32_t BOOST_CONFIRM_MS = 5000UL;

// Re-sending a cancel the unit has not acted on: every 15 s for the first few,
// then every 5 minutes - a boost stuck at full fan is worse than bus traffic.
static constexpr uint32_t BOOST_CANCEL_RETRY_MS = 15UL * 1000UL;
static constexpr uint32_t BOOST_CANCEL_RETRY_SLOW_MS = 5UL * 60UL * 1000UL;
static constexpr uint8_t BOOST_CANCEL_FAST_ATTEMPTS = 4;

class BoostTimer {
 public:
  enum class Action : uint8_t {
    NONE,
    NOT_STARTED,  // our request was not carried out (see BOOST_CONFIRM_MS)
    CANCEL,       // send a cancel now - the first one, or a retry
  };

  // We asked the unit to boost.
  void on_request(uint32_t now) {
    this->arm_(now + BOOST_PERIOD_MS);
    this->request_ms_ = now;
    this->requested_ = true;
    this->cancel_attempts_ = 0;
  }

  // We sent a cancel for a reason of our own (the switch was turned off). Keep
  // watching: if the unit is still boosting when the retry delay is up, poll()
  // asks for another.
  void on_cancel_sent(uint32_t now) {
    this->requested_ = false;
    this->cancel_attempts_ = 1;
    this->arm_(now + BOOST_CANCEL_RETRY_MS);
  }

  // A panel asked for boost on or off. On: the panel times it, we keep only the
  // backstop. Off: nothing left to time - and if the status keeps showing boost
  // anyway, on_status() arms the backstop again.
  void on_panel_command(uint32_t now, bool on) {
    this->requested_ = false;
    this->cancel_attempts_ = 0;
    if (on) {
      this->arm_(now + BOOST_BACKSTOP_MS);
    } else {
      this->armed_ = false;
    }
  }

  // A status telegram arrived. `boost` is the unit's own flag, [6] bit0.
  void on_status(uint32_t now, bool boost) {
    if (boost) {
      this->requested_ = false;  // it took effect
      if (!this->armed_)
        this->arm_(now + BOOST_BACKSTOP_MS);  // rule 1
    } else if (!this->requested_) {
      this->armed_ = false;  // over - by our cancel, the panel's, or anyone's
      this->cancel_attempts_ = 0;
    }
    // else: rule 2 - our request is still on its way, "no boost" means "not yet".
  }

  // Call regularly with the unit's current boost flag.
  Action poll(uint32_t now, bool boost) {
    if (this->requested_ && (now - this->request_ms_) > BOOST_CONFIRM_MS) {
      this->requested_ = false;
      if (!boost) {
        this->armed_ = false;  // nothing is running, so nothing to time out
        return Action::NOT_STARTED;
      }
    }
    if (this->armed_ && static_cast<int32_t>(now - this->deadline_ms_) >= 0) {
      if (this->cancel_attempts_ < UINT8_MAX)
        this->cancel_attempts_++;
      this->arm_(now + (this->cancel_attempts_ < BOOST_CANCEL_FAST_ATTEMPTS ? BOOST_CANCEL_RETRY_MS
                                                                             : BOOST_CANCEL_RETRY_SLOW_MS));
      return Action::CANCEL;
    }
    return Action::NONE;
  }

  bool armed() const { return this->armed_; }
  // Cancels sent for the current boost, including the one poll() just asked for.
  uint8_t cancel_attempts() const { return this->cancel_attempts_; }
  // Time left until poll() acts; meaningful only while armed().
  uint32_t remaining_ms(uint32_t now) const {
    const int32_t left = static_cast<int32_t>(this->deadline_ms_ - now);
    return left > 0 ? static_cast<uint32_t>(left) : 0;
  }

 private:
  void arm_(uint32_t deadline_ms) {
    this->deadline_ms_ = deadline_ms;
    this->armed_ = true;
  }

  uint32_t deadline_ms_{0};
  uint32_t request_ms_{0};
  bool armed_{false};
  bool requested_{false};
  uint8_t cancel_attempts_{0};
};

}  // namespace esphome::flexit_sl4r
