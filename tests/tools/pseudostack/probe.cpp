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

#include "probe.h"

#include "micro_opus/ogg_opus_decoder.h"
#include "micro_opus/opus_packet_decoder.h"
#include "opus.h"
#include "opus_multistream.h"

#include <cstdio>
#include <cstring>
#include <vector>

#ifndef __CPPCHECK__
#include "test_audio_music.h"
#include "test_audio_speech.h"
#endif

// Private libopus ctl (src/opus_private.h), stable since 1.0
#define PROBE_SET_FORCE_MODE_REQUEST 11002
#define PROBE_MODE_SILK_ONLY 1000
#define PROBE_MODE_HYBRID 1001
#define PROBE_MODE_CELT_ONLY 1002

extern "C" uint64_t probe_now_us(void);  // provided by each platform

namespace probe {

namespace {

// Largest frame: 120 ms at 48 kHz, stereo
constexpr size_t MAX_FRAME_SAMPLES = 5760;
// Output buffer for every encode: libopus's own cap on max_data_bytes (1276 bytes x 6 frames).
// For frames over 20 ms opus_encode() sizes a pseudostack buffer from max_data_bytes, so passing
// the cap measures the worst case for any caller's buffer.
constexpr size_t MAX_PACKET = 1276 * 6;

// ----------------------------------------------------------------------------
// Audio source: speech, then music, decoded on the auxiliary pseudostack
// ----------------------------------------------------------------------------

class PcmSource {
public:
    PcmSource(uint32_t fs, uint8_t ch, const probe_stack_t* aux, const probe_stack_t* restore,
              float speech_s, float music_s)
        : fs_(fs), ch_(ch), aux_(aux), restore_(restore), buf_(static_cast<size_t>(fs / 50U) * ch) {
        seg_samples_[0] = static_cast<size_t>(speech_s * static_cast<float>(fs));
        seg_samples_[1] = static_cast<size_t>(music_s * static_cast<float>(fs));
        this->open(0);
    }
    ~PcmSource() {
        delete this->dec_;
    }
    PcmSource(const PcmSource&) = delete;
    PcmSource& operator=(const PcmSource&) = delete;

    // Fills one frame. Returns false once both segments are used up. The decoder writes into its
    // own 20 ms buffer (its minimum output buffer), which frames of any length are copied from.
    bool read(int16_t* dst, size_t frame_samples) {
        if (this->seg_ >= 2) {
            return false;
        }
        probe_stack_install(this->aux_);
        size_t filled = 0;
        while (filled < frame_samples) {
            if (this->seg_left_ == 0) {
                if (this->seg_ + 1 >= 2) {
                    // End of the music segment: pad the last frame with silence
                    memset(dst + filled * ch_, 0, (frame_samples - filled) * ch_ * sizeof(int16_t));
                    this->seg_ = 2;
                    break;
                }
                this->open(this->seg_ + 1);
            }
            if (this->buf_pos_ == this->buf_len_ && !this->refill()) {
                // Clip ran out early: treat the rest of the segment as silence
                memset(dst + filled * ch_, 0, (frame_samples - filled) * ch_ * sizeof(int16_t));
                this->seg_left_ = (this->seg_left_ > frame_samples - filled)
                                      ? this->seg_left_ - (frame_samples - filled)
                                      : 0;
                break;
            }
            size_t take = frame_samples - filled;
            take = (take < this->seg_left_) ? take : this->seg_left_;
            take =
                (take < this->buf_len_ - this->buf_pos_) ? take : this->buf_len_ - this->buf_pos_;
            memcpy(dst + filled * ch_, this->buf_.data() + this->buf_pos_ * ch_,
                   take * ch_ * sizeof(int16_t));
            this->buf_pos_ += take;
            filled += take;
            this->seg_left_ -= take;
        }
        probe_stack_install(this->restore_);
        return true;
    }

private:
    // Decodes the next piece of the clip into buf_. False once the clip is used up or fails.
    bool refill() {
        this->buf_pos_ = 0;
        this->buf_len_ = 0;
        while (this->buf_len_ == 0) {
            size_t consumed = 0;
            size_t got = 0;
            const micro_opus::OggOpusResult r = this->dec_->decode(
                this->in_, this->in_left_, reinterpret_cast<uint8_t*>(this->buf_.data()),
                this->buf_.size() * sizeof(int16_t), consumed, got);
            this->in_ += consumed;
            this->in_left_ -= consumed;
            this->buf_len_ = got;
            if (r != micro_opus::OGG_OPUS_OK ||
                (got == 0 && consumed == 0 && this->dec_->get_pending_samples() == 0)) {
                return false;
            }
        }
        return true;
    }

    void open(int seg) {
        delete this->dec_;
        this->seg_ = seg;
        this->seg_left_ = seg_samples_[seg];
        this->buf_pos_ = 0;
        this->buf_len_ = 0;
        this->dec_ = new micro_opus::OggOpusDecoder(false, fs_, ch_);
        if (seg == 0) {
            this->in_ = test_opus_speech_data;
            this->in_left_ = test_opus_speech_data_size;
        } else {
            this->in_ = test_opus_music_data;
            this->in_left_ = test_opus_music_data_size;
        }
    }

    uint32_t fs_;
    uint8_t ch_;
    const probe_stack_t* aux_;
    const probe_stack_t* restore_;
    size_t seg_samples_[2];
    int seg_ = 0;
    size_t seg_left_ = 0;
    micro_opus::OggOpusDecoder* dec_ = nullptr;
    const uint8_t* in_ = nullptr;
    size_t in_left_ = 0;
    std::vector<int16_t> buf_;  // 20 ms of decoded PCM (frames buf_pos_ to buf_len_ unread)
    size_t buf_pos_ = 0;
    size_t buf_len_ = 0;
};

// ----------------------------------------------------------------------------
// Guarded libopus calls (no destructors in these frames: a longjmp may skip them)
// ----------------------------------------------------------------------------

// An encoder through either API
struct Enc {
    OpusEncoder* raw;
    OpusMSEncoder* ms;
};
void enc_ctl(const Enc& e, int request, opus_int32 value) {
    if (e.ms != nullptr) {
        opus_multistream_encoder_ctl(e.ms, request, value);
    } else {
        opus_encoder_ctl(e.raw, request, value);
    }
}
void enc_destroy(const Enc& e) {
    if (e.ms != nullptr) {
        opus_multistream_encoder_destroy(e.ms);
    } else {
        opus_encoder_destroy(e.raw);
    }
}

// One stream, coupled when stereo; mapping channel i to stream channel i
const unsigned char STREAM_MAPPING[2] = {0, 1};

struct EncCreateCtx {
    uint32_t fs;
    int ch;
    int app;
    bool ms;
    Enc enc;
};
int enc_create_fn(void* p) {
    auto* c = static_cast<EncCreateCtx*>(p);
    int err = OPUS_OK;
    if (c->ms) {
        c->enc.ms = opus_multistream_encoder_create(static_cast<opus_int32>(c->fs), c->ch, 1,
                                                    c->ch - 1, STREAM_MAPPING, c->app, &err);
    } else {
        c->enc.raw = opus_encoder_create(static_cast<opus_int32>(c->fs), c->ch, c->app, &err);
    }
    return err;
}

struct EncodeCtx {
    Enc enc;
    const int16_t* pcm;
    int frame;
    unsigned char* out;
};
int encode_fn(void* p) {
    auto* c = static_cast<EncodeCtx*>(p);
    if (c->enc.ms != nullptr) {
        return opus_multistream_encode(c->enc.ms, c->pcm, c->frame, c->out,
                                       static_cast<opus_int32>(MAX_PACKET));
    }
    return opus_encode(c->enc.raw, c->pcm, c->frame, c->out, static_cast<opus_int32>(MAX_PACKET));
}

struct DecCreateCtx {
    uint32_t fs;
    int ch;         // output channels
    int stream_ch;  // channels coded in the stream
    bool ms;
    OpusDecoder* dec;
    OpusMSDecoder* msdec;
};
int dec_create_fn(void* p) {
    auto* c = static_cast<DecCreateCtx*>(p);
    int err = OPUS_OK;
    if (c->ms) {
        // Stereo out of a mono stream plays it on both channels; mono out of a stereo stream
        // takes the left channel (multistream has no downmix)
        static const unsigned char MONO_TO_BOTH[2] = {0, 0};
        const bool coupled = c->stream_ch == 2;
        const unsigned char* mapping = (c->ch == 2 && !coupled) ? MONO_TO_BOTH : STREAM_MAPPING;
        c->msdec = opus_multistream_decoder_create(static_cast<opus_int32>(c->fs), c->ch, 1,
                                                   coupled ? 1 : 0, mapping, &err);
    } else {
        c->dec = opus_decoder_create(static_cast<opus_int32>(c->fs), c->ch, &err);
    }
    return err;
}

struct DecodeCtx {
    OpusDecoder* dec;
    OpusMSDecoder* msdec;
    const unsigned char* data;
    int len;
    int16_t* pcm;
    int frame;
    int fec;
};
int decode_fn(void* p) {
    auto* c = static_cast<DecodeCtx*>(p);
    if (c->msdec != nullptr) {
        return opus_multistream_decode(c->msdec, c->data, c->len, c->pcm, c->frame, c->fec);
    }
    return opus_decode(c->dec, c->data, c->len, c->pcm, c->frame, c->fec);
}

struct WrapCtx {
    micro_opus::OpusPacketDecoder* dec;
    const uint8_t* data;
    size_t len;
    uint8_t* out;
    size_t out_bytes;
    size_t plc_samples;  // > 0: conceal_loss() instead of decode()
    size_t written;
    size_t consumed;
};
int wrap_fn(void* p) {
    auto* c = static_cast<WrapCtx*>(p);
    if (c->plc_samples > 0) {
        return c->dec->conceal_loss(c->out, c->out_bytes, c->plc_samples, c->written);
    }
    return c->dec->decode(c->data, c->len, c->out, c->out_bytes, c->written, c->consumed);
}

// One run's bookkeeping
struct Run {
    const Options* opt = nullptr;
    Status status = ST_OK;
    int opus_error = 0;
    const char* fatal_msg = "";
    uint32_t calls = 0;
    uint32_t task_stack = 0;

    // Returns false when the run must stop
    bool call(int (*fn)(void*), void* ctx, int* ret) {
        if (this->opt->hooks.pre != nullptr) {
            this->opt->hooks.pre();
        }
        probe_call_status_t st = probe_guarded_call(fn, ctx, ret);
        if (this->opt->hooks.post != nullptr) {
            uint32_t used = this->opt->hooks.post();
            if (used > this->task_stack) {
                this->task_stack = used;
            }
        }
        ++this->calls;
        if (st == PROBE_CALL_OVERFLOW) {
            this->status = ST_OVERFLOW;
            return false;
        }
        if (st == PROBE_CALL_FATAL) {
            this->status = ST_FATAL;
            this->fatal_msg = probe_last_fatal();
            return false;
        }
        return true;
    }
    void opus_fail(int err) {
        this->status = ST_OPUS_ERROR;
        this->opus_error = err;
    }
};

void apply_encoder_settings(const Enc& enc, const Case& c) {
    enc_ctl(enc, OPUS_SET_COMPLEXITY(c.complexity));
    enc_ctl(enc, OPUS_SET_BITRATE(c.bitrate));
    if (c.mode == SM_SILK) {
        enc_ctl(enc, PROBE_SET_FORCE_MODE_REQUEST, PROBE_MODE_SILK_ONLY);
    } else if (c.mode == SM_HYBRID) {
        enc_ctl(enc, PROBE_SET_FORCE_MODE_REQUEST, PROBE_MODE_HYBRID);
    } else if (c.mode == SM_CELT) {
        enc_ctl(enc, PROBE_SET_FORCE_MODE_REQUEST, PROBE_MODE_CELT_ONLY);
    }
    if (c.bandwidth != OPUS_AUTO) {
        enc_ctl(enc, OPUS_SET_BANDWIDTH(c.bandwidth));
    }
    if (c.fec != 0U) {
        enc_ctl(enc, OPUS_SET_INBAND_FEC(1));
        enc_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(20));
    }
    if (c.dtx != 0U) {
        enc_ctl(enc, OPUS_SET_DTX(1));
    }
    if (c.cbr != 0U) {
        enc_ctl(enc, OPUS_SET_VBR(0));
    }
}

// SM_SWITCH bitrate schedule: steps through SILK, hybrid and CELT territory every 200 ms
int32_t switch_bitrate(uint32_t frame_index, uint16_t frame_x10, uint8_t ch) {
    static const int32_t STEPS[] = {9000, 24000, 64000, 14000, 96000, 32000};
    uint32_t ms = frame_index * frame_x10 / 10U;
    return STEPS[(ms / 200U) % (sizeof(STEPS) / sizeof(STEPS[0]))] * ch;
}

// Per-run scratch buffers (static: too big for small task stacks; one run at a time per thread)
struct Scratch {
    int16_t pcm[MAX_FRAME_SAMPLES * 2];
    int16_t out[MAX_FRAME_SAMPLES * 2];
    unsigned char pkt[2][MAX_PACKET];
};
thread_local Scratch* tl_scratch = nullptr;

Scratch* scratch() {
    if (tl_scratch == nullptr) {
        tl_scratch = new Scratch();
    }
    return tl_scratch;
}

void run_encode(const Case& c, const probe_stack_t* ps, const probe_stack_t* aux, Run& run) {
    Scratch* s = scratch();
    PcmSource src(c.fs, c.ch, aux, ps, run.opt->speech_s, run.opt->music_s);
    probe_stack_install(ps);

    EncCreateCtx cc = {c.fs, c.ch, c.app, c.ms != 0U, {nullptr, nullptr}};
    int err = OPUS_OK;
    if (!run.call(enc_create_fn, &cc, &err)) {
        return;
    }
    if (err != OPUS_OK || (cc.enc.raw == nullptr && cc.enc.ms == nullptr)) {
        run.opus_fail(err);
        return;
    }
    apply_encoder_settings(cc.enc, c);

    const int frame = static_cast<int>(c.fs / 10U * c.frame_x10 / 1000U);
    EncodeCtx ec = {cc.enc, s->pcm, frame, s->pkt[0]};
    while (src.read(s->pcm, static_cast<size_t>(frame))) {
        int ret = 0;
        if (!run.call(encode_fn, &ec, &ret)) {
            break;
        }
        if (ret < 0) {
            run.opus_fail(ret);
            break;
        }
    }
    enc_destroy(cc.enc);
}

// Decodes one packet (or conceals one, data == nullptr) through OpusPacketDecoder, draining
// any output that did not fit. Returns false when the run must stop.
bool wrap_decode(micro_opus::OpusPacketDecoder* dec, const uint8_t* data, size_t len,
                 size_t plc_samples, size_t out_bytes, Scratch* s, Run& run) {
    WrapCtx w = {dec, data, len, reinterpret_cast<uint8_t*>(s->out), out_bytes, plc_samples, 0, 0};
    // Each call passes the same packet until it is consumed (nothing is pending after that);
    // concealment's pending output needs no input (decode() ignores it)
    do {
        int ret = 0;
        if (!run.call(wrap_fn, &w, &ret)) {
            return false;
        }
        if (ret < 0) {
            run.opus_fail(ret);
            return false;
        }
        w.plc_samples = 0;
    } while (dec->get_pending_bytes() > 0);
    return true;
}

void run_decode_wrapper(const Case& c, const probe_stack_t* ps, const probe_stack_t* aux,
                        Run& run) {
    Scratch* s = scratch();
    PcmSource src(48000, c.ch, aux, aux, run.opt->speech_s, run.opt->music_s);
    probe_stack_install(aux);
    int err = OPUS_OK;
    OpusEncoder* gen = opus_encoder_create(48000, c.ch, c.app, &err);
    if (err != OPUS_OK || gen == nullptr) {
        run.opus_fail(err);
        probe_stack_install(ps);
        return;
    }
    apply_encoder_settings(Enc{gen, nullptr}, c);
    auto* dec = new micro_opus::OpusPacketDecoder(c.out_fs, c.out_ch);

    const int gen_frame = static_cast<int>(48000U / 10U * c.frame_x10 / 1000U);
    const size_t out_frame = c.out_fs / 10U * c.frame_x10 / 1000U;
    const size_t out_bytes =
        static_cast<size_t>(c.out_fs) / 10U * c.dec_buf_x10 / 1000U * c.out_ch * sizeof(int16_t);
    uint32_t index = 0;
    while (true) {
        probe_stack_install(aux);
        if (!src.read(s->pcm, static_cast<size_t>(gen_frame))) {
            break;
        }
        if (c.mode == SM_SWITCH) {
            opus_encoder_ctl(gen, OPUS_SET_BITRATE(switch_bitrate(index, c.frame_x10, c.ch)));
        }
        int len =
            opus_encode(gen, s->pcm, gen_frame, s->pkt[0], static_cast<opus_int32>(MAX_PACKET));
        probe_stack_install(ps);
        if (len < 0) {
            run.opus_fail(len);
            break;
        }
        const bool lost = (c.loss != LOSS_NONE) && (index % 5U == 3U);
        ++index;
        const bool ok =
            lost ? wrap_decode(dec, nullptr, 0, out_frame, out_bytes, s, run)
                 : wrap_decode(dec, s->pkt[0], static_cast<size_t>(len), 0, out_bytes, s, run);
        if (!ok) {
            break;
        }
    }
    delete dec;
    opus_encoder_destroy(gen);
}

void run_decode(const Case& c, const probe_stack_t* ps, const probe_stack_t* aux, Run& run) {
    if (c.dec_buf_x10 != 0) {
        run_decode_wrapper(c, ps, aux, run);
        return;
    }
    Scratch* s = scratch();
    PcmSource src(48000, c.ch, aux, aux, run.opt->speech_s, run.opt->music_s);

    // Stream generator, on the auxiliary pseudostack
    probe_stack_install(aux);
    int err = OPUS_OK;
    OpusEncoder* gen = opus_encoder_create(48000, c.ch, c.app, &err);
    if (err != OPUS_OK || gen == nullptr) {
        run.opus_fail(err);
        probe_stack_install(ps);
        return;
    }
    apply_encoder_settings(Enc{gen, nullptr}, c);

    probe_stack_install(ps);
    DecCreateCtx dc = {c.out_fs, c.out_ch, c.ch, c.ms != 0U, nullptr, nullptr};
    if (!run.call(dec_create_fn, &dc, &err)) {
        opus_encoder_destroy(gen);
        return;
    }
    if (err != OPUS_OK || (dc.dec == nullptr && dc.msdec == nullptr)) {
        run.opus_fail(err);
        opus_encoder_destroy(gen);
        return;
    }

    const int gen_frame = static_cast<int>(48000U / 10U * c.frame_x10 / 1000U);
    const int out_frame = static_cast<int>(c.out_fs / 10U * c.frame_x10 / 1000U);
    uint32_t index = 0;
    bool fec_pending = false;
    DecodeCtx d = {dc.dec, dc.msdec, nullptr, 0, s->out, out_frame, 0};

    while (true) {
        probe_stack_install(aux);
        bool more = src.read(s->pcm, static_cast<size_t>(gen_frame));
        if (!more) {
            break;
        }
        if (c.mode == SM_SWITCH) {
            opus_encoder_ctl(gen, OPUS_SET_BITRATE(switch_bitrate(index, c.frame_x10, c.ch)));
        }
        int len =
            opus_encode(gen, s->pcm, gen_frame, s->pkt[0], static_cast<opus_int32>(MAX_PACKET));
        probe_stack_install(ps);
        if (len < 0) {
            run.opus_fail(len);
            break;
        }

        // Lose one packet in five (never the first)
        const bool lost = (c.loss != LOSS_NONE) && (index % 5U == 3U);
        ++index;
        int ret = 0;
        if (lost) {
            if (c.loss == LOSS_PLC) {
                d.data = nullptr;
                d.len = 0;
                d.frame = out_frame;
                d.fec = 0;
                if (!run.call(decode_fn, &d, &ret)) {
                    break;
                }
                if (ret < 0) {
                    run.opus_fail(ret);
                    break;
                }
            } else {
                fec_pending = true;  // recovered from the next packet
            }
            continue;
        }
        if (fec_pending) {
            d.data = s->pkt[0];
            d.len = len;
            d.frame = out_frame;
            d.fec = 1;
            if (!run.call(decode_fn, &d, &ret)) {
                break;
            }
            if (ret < 0) {
                run.opus_fail(ret);
                break;
            }
            fec_pending = false;
        }
        d.data = s->pkt[0];
        d.len = len;
        d.frame = out_frame;
        d.fec = 0;
        if (!run.call(decode_fn, &d, &ret)) {
            break;
        }
        if (ret < 0) {
            run.opus_fail(ret);
            break;
        }
    }
    if (dc.msdec != nullptr) {
        opus_multistream_decoder_destroy(dc.msdec);
    } else {
        opus_decoder_destroy(dc.dec);
    }
    opus_encoder_destroy(gen);
}

struct OneRun {
    Status status;
    size_t painted;
    size_t aux_hwm;
    Run run;
};

OneRun run_once(const Case& c, const Buffers& buf, const Options& opt, size_t limit) {
    probe_stack_t ps = {buf.probe, limit};
    probe_stack_t aux = {buf.aux, buf.aux_size};
    probe_stack_paint(buf.probe, buf.probe_size);
    probe_stack_paint(buf.aux, buf.aux_size);

    OneRun r = {};
    r.run.opt = &opt;
    if (c.kind == KIND_ENCODE) {
        run_encode(c, &ps, &aux, r.run);
    } else {
        run_decode(c, &ps, &aux, r.run);
    }
    r.status = r.run.status;
    r.painted = probe_stack_painted_hwm(buf.probe, buf.probe_size);
    r.aux_hwm = probe_stack_painted_hwm(buf.aux, buf.aux_size);
    return r;
}

const char* app_name(int app) {
    switch (app) {
        case OPUS_APPLICATION_VOIP:
            return "voip";
        case OPUS_APPLICATION_AUDIO:
            return "audio";
        case OPUS_APPLICATION_RESTRICTED_LOWDELAY:
            return "lowdelay";
        case OPUS_APPLICATION_RESTRICTED_SILK:
            return "r_silk";
        case OPUS_APPLICATION_RESTRICTED_CELT:
            return "r_celt";
        default:
            return "?";
    }
}

const char* mode_name(StreamMode m) {
    static const char* const NAMES[] = {"auto", "silk", "hybrid", "celt", "switch"};
    return NAMES[m];
}

const char* bw_name(int bw) {
    switch (bw) {
        case OPUS_BANDWIDTH_NARROWBAND:
            return "nb";
        case OPUS_BANDWIDTH_MEDIUMBAND:
            return "mb";
        case OPUS_BANDWIDTH_WIDEBAND:
            return "wb";
        case OPUS_BANDWIDTH_SUPERWIDEBAND:
            return "swb";
        case OPUS_BANDWIDTH_FULLBAND:
            return "fb";
        default:
            return "auto";
    }
}

const char* status_name(Status s) {
    static const char* const NAMES[] = {"ok", "overflow", "fatal", "opus_error"};
    return NAMES[s];
}

// ----------------------------------------------------------------------------
// Case lists
// ----------------------------------------------------------------------------

const uint16_t ALL_FRAMES[] = {25, 50, 100, 200, 400, 600, 800, 1000, 1200};
const uint32_t ALL_FS[] = {8000, 12000, 16000, 24000, 48000};

Case enc_case(uint32_t fs, uint8_t ch, int app, uint16_t frame, uint8_t cx, int32_t br,
              StreamMode mode, uint8_t fec) {
    Case c = {};
    c.kind = KIND_ENCODE;
    c.fs = fs;
    c.ch = ch;
    c.app = app;
    c.frame_x10 = frame;
    c.complexity = cx;
    c.bitrate = br;
    c.mode = mode;
    c.bandwidth = OPUS_AUTO;
    c.fec = fec;
    return c;
}

// Stream recipes for decode cases
struct StreamRecipe {
    StreamMode mode;
    int bandwidth;
    int app;
    int32_t bitrate_per_ch;
};
const StreamRecipe STREAMS[] = {
    {SM_SILK, OPUS_BANDWIDTH_NARROWBAND, OPUS_APPLICATION_VOIP, 12000},
    {SM_SILK, OPUS_BANDWIDTH_WIDEBAND, OPUS_APPLICATION_VOIP, 16000},
    {SM_HYBRID, OPUS_BANDWIDTH_SUPERWIDEBAND, OPUS_APPLICATION_AUDIO, 24000},
    {SM_HYBRID, OPUS_BANDWIDTH_FULLBAND, OPUS_APPLICATION_AUDIO, 32000},
    {SM_CELT, OPUS_BANDWIDTH_NARROWBAND, OPUS_APPLICATION_AUDIO, 32000},
    {SM_CELT, OPUS_BANDWIDTH_FULLBAND, OPUS_APPLICATION_AUDIO, 96000},
    {SM_SWITCH, OPUS_AUTO, OPUS_APPLICATION_AUDIO, 32000},
};

Case dec_case(const StreamRecipe& s, uint8_t ch, uint16_t frame, uint32_t out_fs, uint8_t out_ch,
              Loss loss) {
    Case c = {};
    c.kind = KIND_DECODE;
    c.fs = 48000;
    c.ch = ch;
    c.app = s.app;
    c.frame_x10 = frame;
    c.complexity = 5;
    c.bitrate = s.bitrate_per_ch * ch;
    c.mode = s.mode;
    c.bandwidth = s.bandwidth;
    c.fec = (loss == LOSS_FEC) ? 1 : 0;
    c.out_fs = out_fs;
    c.out_ch = out_ch;
    c.loss = loss;
    return c;
}

void full_encode_cases(std::vector<Case>& out, const uint32_t* fss, size_t nfs,
                       const uint16_t* frames, size_t nframes, const uint8_t* cxs, size_t ncx,
                       bool all_bitrates, bool forced_modes, bool fec_axis, bool restricted) {
    static const int32_t BITRATE_PER_CH[] = {10000, 32000, 128000};
    for (size_t f = 0; f < nfs; ++f) {
        for (uint8_t ch = 1; ch <= 2; ++ch) {
            for (size_t fr = 0; fr < nframes; ++fr) {
                for (size_t x = 0; x < ncx; ++x) {
                    for (size_t b = (all_bitrates ? 0 : 1); b < (all_bitrates ? 3U : 2U); ++b) {
                        for (uint8_t fec = 0; fec <= (fec_axis ? 1 : 0); ++fec) {
                            const int32_t br = BITRATE_PER_CH[b] * ch;
                            const int apps[] = {OPUS_APPLICATION_VOIP, OPUS_APPLICATION_AUDIO};
                            for (int app : apps) {
                                const int nmodes = forced_modes ? 4 : 1;
                                for (int m = 0; m < nmodes; ++m) {
                                    out.push_back(enc_case(fss[f], ch, app, frames[fr], cxs[x], br,
                                                           static_cast<StreamMode>(m), fec));
                                }
                            }
                            out.push_back(enc_case(fss[f], ch, OPUS_APPLICATION_RESTRICTED_LOWDELAY,
                                                   frames[fr], cxs[x], br, SM_AUTO, fec));
                            if (restricted) {
                                out.push_back(enc_case(fss[f], ch, OPUS_APPLICATION_RESTRICTED_SILK,
                                                       frames[fr], cxs[x], br, SM_AUTO, fec));
                                out.push_back(enc_case(fss[f], ch, OPUS_APPLICATION_RESTRICTED_CELT,
                                                       frames[fr], cxs[x], br, SM_AUTO, fec));
                            }
                        }
                    }
                }
            }
        }
    }
}

void full_decode_cases(std::vector<Case>& out, const uint16_t* frames, size_t nframes,
                       const uint32_t* out_fss, size_t nout) {
    for (const StreamRecipe& s : STREAMS) {
        for (uint8_t ch = 1; ch <= 2; ++ch) {
            for (size_t fr = 0; fr < nframes; ++fr) {
                for (size_t o = 0; o < nout; ++o) {
                    for (uint8_t och = 1; och <= 2; ++och) {
                        for (int l = 0; l < 3; ++l) {
                            out.push_back(
                                dec_case(s, ch, frames[fr], out_fss[o], och, static_cast<Loss>(l)));
                        }
                    }
                }
            }
        }
    }
}

}  // namespace

void build_cases(const char* profile, std::vector<Case>& out) {
    static const uint8_t ALL_CX[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    const size_t NF = sizeof(ALL_FRAMES) / sizeof(ALL_FRAMES[0]);
    const size_t NFS = sizeof(ALL_FS) / sizeof(ALL_FS[0]);

    if (strcmp(profile, "full") == 0 || strcmp(profile, "encode") == 0) {
        full_encode_cases(out, ALL_FS, NFS, ALL_FRAMES, NF, ALL_CX, 11, true, true, true, true);
        // DTX and CBR, which the sweep above leaves at their defaults
        for (uint32_t fs : ALL_FS) {
            for (uint8_t ch = 1; ch <= 2; ++ch) {
                for (uint16_t fr : ALL_FRAMES) {
                    for (uint8_t cx : {uint8_t{0}, uint8_t{5}, uint8_t{10}}) {
                        for (int app : {OPUS_APPLICATION_VOIP, OPUS_APPLICATION_AUDIO}) {
                            Case c = enc_case(fs, ch, app, fr, cx, 24000 * ch, SM_AUTO, 0);
                            c.dtx = 1;
                            out.push_back(c);
                            c.dtx = 0;
                            c.cbr = 1;
                            out.push_back(c);
                        }
                    }
                }
            }
        }
    }
    if (strcmp(profile, "full") == 0 || strcmp(profile, "decode") == 0) {
        full_decode_cases(out, ALL_FRAMES, NF, ALL_FS, NFS);
    }
    if (strcmp(profile, "full") == 0 || strcmp(profile, "multistream") == 0) {
        // The same encode and decode grids through the multistream API
        const size_t first = out.size();
        full_encode_cases(out, ALL_FS, NFS, ALL_FRAMES, NF, ALL_CX, 11, true, true, true, true);
        full_decode_cases(out, ALL_FRAMES, NF, ALL_FS, NFS);
        for (size_t i = first; i < out.size(); ++i) {
            out[i].ms = 1;
        }
    }
    if (strcmp(profile, "wrapper") == 0) {
        // OpusPacketDecoder with a 20 ms output buffer, its minimum (the partial path for longer
        // packets), and a 120 ms one (the whole-packet fast path, unless PROBE_GSS is below its
        // size)
        for (uint16_t buf : {uint16_t{200}, uint16_t{1200}}) {
            for (const StreamRecipe& sr : STREAMS) {
                for (uint8_t ch = 1; ch <= 2; ++ch) {
                    for (uint16_t fr : ALL_FRAMES) {
                        for (uint32_t ofs : ALL_FS) {
                            for (uint8_t och = 1; och <= 2; ++och) {
                                for (Loss l : {LOSS_NONE, LOSS_PLC}) {
                                    Case c = dec_case(sr, ch, fr, ofs, och, l);
                                    c.dec_buf_x10 = buf;
                                    out.push_back(c);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (strcmp(profile, "device") == 0) {
        // On-target subset, generated from the host sweeps (analyze.py device-cases): the worst
        // configuration of every (channels, rate, frame) group for both arithmetics, plus a grid
        // over the coding paths for the native task-stack numbers.
        static const Case DEVICE_CASES[] = {
#include "device_cases.inc"
        };
        out.insert(out.end(), DEVICE_CASES,
                   DEVICE_CASES + sizeof(DEVICE_CASES) / sizeof(DEVICE_CASES[0]));
    }
    if (strcmp(profile, "spot") == 0) {
        // Only the worst case of each (kind, API, channels) group from the host sweeps
        // (analyze.py spot-cases), for a quick on-target check
        static const Case SPOT_CASES[] = {
#include "spot_cases.inc"
        };
        out.insert(out.end(), SPOT_CASES, SPOT_CASES + sizeof(SPOT_CASES) / sizeof(SPOT_CASES[0]));
    }
    if (strcmp(profile, "quick") == 0) {
        static const uint32_t FS[] = {16000, 48000};
        static const uint16_t FR[] = {200, 1200};
        static const uint8_t CX[] = {10};
        static const uint32_t OFS[] = {48000};
        full_encode_cases(out, FS, 2, FR, 2, CX, 1, false, false, false, false);
        full_decode_cases(out, FR, 2, OFS, 1);
    }
}

Result run_case(const Case& c, const Buffers& buf, const Options& opt) {
    Result res = {};
    const uint64_t t0 = probe_now_us();
    OneRun first = run_once(c, buf, opt, buf.probe_size);
    res.elapsed_ms = static_cast<uint32_t>((probe_now_us() - t0) / 1000U);
    res.status = first.status;
    res.painted = first.painted;
    res.aux_hwm = first.aux_hwm;
    res.calls = first.run.calls;
    res.task_stack = first.run.task_stack;
    res.opus_error = first.run.opus_error;
    res.fatal_msg = first.run.fatal_msg;
    if (res.status != ST_OK || !opt.verify) {
        return res;
    }

    // Exact pass: the bound at the painted HWM must hold. If a PUSH crosses it (an allocation
    // whose top bytes were never written), bisect for the smallest bound that holds.
    Options quiet = opt;
    quiet.hooks = {nullptr, nullptr};
    OneRun check = run_once(c, buf, quiet, res.painted);
    if (check.status == ST_OK) {
        res.exact = res.painted;
        res.verified = 1;
        return res;
    }
    if (check.status != ST_OVERFLOW) {
        res.status = check.status;
        return res;
    }
    size_t lo = res.painted;     // fails
    size_t hi = buf.probe_size;  // passes (first run)
    while (hi - lo > 1) {
        const size_t mid = lo + (hi - lo) / 2;
        OneRun r = run_once(c, buf, quiet, mid);
        if (r.status == ST_OK) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    res.exact = hi;
    res.verified = 1;
    return res;
}

const char* csv_header() {
    return "kind,variant,fs,ch,app,frame_ms,complexity,bitrate,mode,bandwidth,fec,dtx,cbr,out_fs,"
           "out_ch,loss,status,painted,exact,verified,aux_hwm,task_stack,calls,elapsed_ms,"
           "opus_error,fatal,dec_buf_ms,ms";
}

void csv_line(char* out, size_t out_size, const char* variant, const Case& c, const Result& r) {
    static const char* const LOSS[] = {"none", "plc", "fec"};
    // A libopus assertion message can contain commas; keep it one CSV field
    char fatal[96] = "-";
    if (r.fatal_msg != nullptr && r.fatal_msg[0] != '\0') {
        snprintf(fatal, sizeof(fatal), "%s", r.fatal_msg);
        for (char* p = fatal; *p != '\0'; ++p) {
            if (*p == ',' || *p == '\n') {
                *p = ';';
            }
        }
    }
    snprintf(out, out_size,
             "%s,%s,%u,%u,%s,%u.%u,%u,%ld,%s,%s,%u,%u,%u,%u,%u,%s,%s,%u,%u,%u,%u,%u,%u,%u,%d,%s,%u."
             "%u,%u",
             c.kind == KIND_ENCODE ? "enc" : "dec", variant, static_cast<unsigned>(c.fs),
             static_cast<unsigned>(c.ch), app_name(c.app), c.frame_x10 / 10U, c.frame_x10 % 10U,
             static_cast<unsigned>(c.complexity), static_cast<long>(c.bitrate), mode_name(c.mode),
             bw_name(c.bandwidth), static_cast<unsigned>(c.fec), static_cast<unsigned>(c.dtx),
             static_cast<unsigned>(c.cbr), static_cast<unsigned>(c.out_fs),
             static_cast<unsigned>(c.out_ch), LOSS[c.loss], status_name(r.status),
             static_cast<unsigned>(r.painted), static_cast<unsigned>(r.exact),
             static_cast<unsigned>(r.verified), static_cast<unsigned>(r.aux_hwm),
             static_cast<unsigned>(r.task_stack), static_cast<unsigned>(r.calls),
             static_cast<unsigned>(r.elapsed_ms), r.opus_error, fatal, c.dec_buf_x10 / 10U,
             c.dec_buf_x10 % 10U, static_cast<unsigned>(c.ms));
}

size_t encoder_state_bytes(uint8_t ch) {
    return static_cast<size_t>(opus_encoder_get_size(ch));
}

size_t decoder_state_bytes(uint8_t ch) {
    return static_cast<size_t>(opus_decoder_get_size(ch));
}

}  // namespace probe
