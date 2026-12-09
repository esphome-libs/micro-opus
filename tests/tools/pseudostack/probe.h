// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Pseudostack probe: measures how much of the Opus pseudostack each encode/decode configuration
// really uses. Shared by the host driver (host_main.cpp) and the ESP-IDF app (esp/).
//
// Each case runs twice:
//   1. with the probe buffer painted and the overflow bound at its end; the highest byte that lost
//      its paint is the painted high-water mark (HWM)
//   2. with the bound moved to exactly that HWM; if no PUSH crosses it, the painted HWM is the true
//      peak of the pseudostack pointer, not just of the bytes written. If one does, the bound is
//      bisected to the smallest one that passes.
//
// Audio for the encoder (and for the streams the decoder cases decode) comes from the embedded
// speech and music clips, decoded with OggOpusDecoder on a second, auxiliary pseudostack so that
// none of that work shows up in the measurement.

#pragma once

#include "probe_shim.h"
#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace probe {

enum CaseKind : uint8_t { KIND_ENCODE = 0, KIND_DECODE = 1 };

// Loss handling for decode cases
enum Loss : uint8_t { LOSS_NONE = 0, LOSS_PLC = 1, LOSS_FEC = 2 };

// Stream modes for decode cases (and forced modes for encode cases)
enum StreamMode : uint8_t {
    SM_AUTO = 0,    // encoder decides
    SM_SILK = 1,    // OPUS_SET_FORCE_MODE(MODE_SILK_ONLY)
    SM_HYBRID = 2,  // OPUS_SET_FORCE_MODE(MODE_HYBRID)
    SM_CELT = 3,    // OPUS_SET_FORCE_MODE(MODE_CELT_ONLY)
    SM_SWITCH = 4,  // auto, with the bitrate cycled to force SILK/hybrid/CELT transitions
};

struct Case {
    CaseKind kind;
    // Encoder settings (encode cases), or the settings of the stream the decoder sees
    uint32_t fs;         // encoder sample rate (decode cases: always 48000)
    uint8_t ch;          // encoder / stream channels
    int app;             // OPUS_APPLICATION_*
    uint16_t frame_x10;  // frame duration in tenths of a ms (25 = 2.5 ms)
    uint8_t complexity;
    int32_t bitrate;
    StreamMode mode;
    int bandwidth;  // OPUS_AUTO or OPUS_BANDWIDTH_*
    uint8_t fec;    // inband FEC (with 20% expected loss)
    uint8_t dtx;
    uint8_t cbr;
    // Decoder settings (decode cases)
    uint32_t out_fs;
    uint8_t out_ch;
    Loss loss;
    // Decode through micro_opus::OpusPacketDecoder with an output buffer of this many tenths of a
    // ms (it splits a packet that does not fit into Opus frames). 0: raw opus_decode() with a
    // buffer the size of the packet. Wrapper cases have no FEC (the wrapper has no FEC API).
    uint16_t dec_buf_x10;
    // Encode or decode through the multistream API (one stream, coupled when stereo) instead of
    // opus_encode()/opus_decode(). The multistream layer adds its own pseudostack buffers.
    uint8_t ms;
};

enum Status : uint8_t {
    ST_OK = 0,
    ST_OVERFLOW = 1,  // used more than the whole probe buffer
    ST_FATAL = 2,     // a hardening check other than the pseudostack bound fired
    ST_OPUS_ERROR = 3,
};

struct Result {
    Status status;
    size_t painted;       // painted HWM (bytes)
    size_t exact;         // verified pointer HWM (bytes); 0 when not verified
    uint8_t verified;     // exact holds a verified value
    size_t aux_hwm;       // auxiliary pseudostack HWM (sanity check on its size)
    uint32_t calls;       // measured libopus calls
    uint32_t task_stack;  // deepest native stack below the probe's call site (hooks), 0 if unknown
    uint32_t elapsed_ms;  // wall time of the painted run
    int opus_error;
    const char* fatal_msg;
};

struct Buffers {
    char* probe;
    size_t probe_size;
    char* aux;
    size_t aux_size;
};

// Optional hooks around every measured libopus call (the ESP app paints and measures the native
// task stack in them). pre() runs right before the guarded call, post() right after.
struct Hooks {
    void (*pre)(void);
    uint32_t (*post)(void);  // returns native stack bytes used by the call just made
};

struct Options {
    float speech_s = 1.0f;  // seconds of speech fed first
    float music_s = 1.0f;   // then seconds of music
    bool verify = true;     // second (exact) run
    Hooks hooks = {nullptr, nullptr};
};

// Case lists. Profiles: "full" (host sweep, raw and multistream API), "encode", "decode",
// "multistream", "wrapper" (decode through OpusPacketDecoder), "device" (on-target subset),
// "spot" (the per-group worst cases only), "quick" (smoke test)
void build_cases(const char* profile, std::vector<Case>& out);

Result run_case(const Case& c, const Buffers& buf, const Options& opt);

// CSV output
const char* csv_header();
// Writes one CSV line (no newline) for a case and its result into out (size >= 256).
void csv_line(char* out, size_t out_size, const char* variant, const Case& c, const Result& r);

// libopus state sizes for reference
size_t encoder_state_bytes(uint8_t ch);
size_t decoder_state_bytes(uint8_t ch);

}  // namespace probe
