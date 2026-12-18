// Copyright 2025 Kevin Ahrendt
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

/* Ogg Opus to WAV Converter
 * Converts .opus files to .wav format using microOpus
 */

#include "micro_opus/ogg_opus_decoder.h"
#include "wav_writer.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <vector>

// Output buffer until the OpusHead gives the format: 20 ms of 48 kHz stereo, which any header call
// takes. Then it holds 120 ms, the longest packet, unless --output-frames sets it.
static const size_t HEADER_PCM_SAMPLES = static_cast<size_t>(960) * 2;
static const size_t DEFAULT_CHUNK_SIZE = 4096;

static void print_usage(const char* program_name) {
    std::cerr << "Usage: " << program_name
              << " <input.opus> <output.wav> [--output-frames <n>] [--chunk-size <bytes>]\n";
    std::cerr << "\nConverts an Ogg Opus file to WAV format.\n";
    std::cerr << "\n  --output-frames <n>    Give decode() an output buffer of exactly n frames\n";
    std::cerr << "                         (at least 20 ms at the stream's rate, at most 65536),\n";
    std::cerr << "                         so longer packets are output across several calls\n";
    std::cerr << "                         (default: 120 ms, any packet).\n";
    std::cerr << "  --chunk-size <bytes>   Bytes of input read and fed per round (default "
              << DEFAULT_CHUNK_SIZE << ").\n";
}

static void print_error_description(micro_opus::OggOpusResult result) {
    switch (result) {
        case micro_opus::OGG_OPUS_INPUT_INVALID:
            std::cerr << " (OGG_OPUS_INPUT_INVALID - Invalid Ogg/Opus stream)";
            break;
        case micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL:
            std::cerr << " (OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL)";
            break;
        case micro_opus::OGG_OPUS_DECODE_ERROR:
            std::cerr << " (OGG_OPUS_DECODE_ERROR - Decode failed)";
            break;
        default:
            break;
    }
}

int main(int argc, char* argv[]) {
    try {
        const char* input_file = nullptr;
        const char* output_file = nullptr;
        size_t output_frames = 0;  // 0 = 120 ms, any packet
        size_t chunk_size = DEFAULT_CHUNK_SIZE;

        for (int i = 1; i < argc; ++i) {
            const bool is_frames = std::strcmp(argv[i], "--output-frames") == 0;
            const bool is_chunk = std::strcmp(argv[i], "--chunk-size") == 0;
            if (is_frames || is_chunk) {
                if (i + 1 >= argc) {
                    print_usage(argv[0]);
                    return 1;
                }
                const long value = std::strtol(argv[++i], nullptr, 10);
                if (is_frames) {
                    // The 20 ms minimum depends on the stream's rate, checked once it is known
                    if (value < 1 || value > 65536) {
                        std::cerr << "Error: --output-frames must be at most 65536\n";
                        return 1;
                    }
                    output_frames = static_cast<size_t>(value);
                } else {
                    if (value < 1) {
                        std::cerr << "Error: --chunk-size must be at least 1\n";
                        return 1;
                    }
                    chunk_size = static_cast<size_t>(value);
                }
            } else if (input_file == nullptr) {
                input_file = argv[i];
            } else if (output_file == nullptr) {
                output_file = argv[i];
            } else {
                print_usage(argv[0]);
                return 1;
            }
        }
        if (input_file == nullptr || output_file == nullptr) {
            print_usage(argv[0]);
            return 1;
        }

        // Open input file
        std::ifstream input(input_file, std::ios::binary);
        if (!input) {
            std::cerr << "Error: Could not open input file: " << input_file << "\n";
            return 1;
        }

        // Create Ogg Opus decoder
        micro_opus::OggOpusDecoder decoder;

        // Input buffer - just read chunks sequentially, decoder handles buffering internally
        std::vector<uint8_t> input_buffer(chunk_size);

        // Output PCM buffer - resized once the format is known: to --output-frames, or to 120 ms
        std::vector<int16_t> pcm_buffer(HEADER_PCM_SAMPLES);

        WavWriter* wav_writer = nullptr;
        bool decoder_initialized = false;
        size_t total_packets = 0;
        size_t audio_packets = 0;
        size_t total_bytes_read = 0;
        size_t total_bytes_consumed = 0;
        size_t decode_calls = 0;

        // Process file - read chunks and feed directly to decoder
        while (input) {
            // Read a chunk from file
            input.read(reinterpret_cast<char*>(input_buffer.data()),
                       static_cast<std::streamsize>(chunk_size));
            std::streamsize bytes_read = input.gcount();

            if (bytes_read == 0) {
                break;  // EOF reached
            }

            total_bytes_read += static_cast<size_t>(bytes_read);

            // Decode from this chunk - decoder may need multiple calls per chunk, and more after it
            // while output is pending
            size_t chunk_offset = 0;
            while (chunk_offset < static_cast<size_t>(bytes_read) ||
                   decoder.get_pending_samples() > 0) {
                size_t consumed = 0;
                size_t samples = 0;

                decode_calls++;

                micro_opus::OggOpusResult result =
                    decoder.decode(input_buffer.data() + chunk_offset,
                                   static_cast<size_t>(bytes_read) - chunk_offset,
                                   reinterpret_cast<uint8_t*>(pcm_buffer.data()),
                                   pcm_buffer.size() * sizeof(int16_t), consumed, samples);

                total_bytes_consumed += consumed;
                chunk_offset += consumed;

                // Check if decoder is now initialized (after OpusHead parsed)
                if (!decoder_initialized && decoder.is_initialized()) {
                    decoder_initialized = true;

                    uint32_t sample_rate = decoder.get_sample_rate();
                    uint8_t channels = decoder.get_channels();

                    std::cout << "Opus stream info:\n";
                    std::cout << "  Sample rate: " << sample_rate << " Hz\n";
                    std::cout << "  Channels: " << static_cast<int>(channels)
                              << (channels == 1 ? " (mono)" : " (stereo)") << "\n";
                    std::cout << "  Pre-skip: " << decoder.get_pre_skip() << " samples\n";

                    if (output_frames > 0) {
                        // The decoder's minimum for mono and stereo streams: 20 ms per call
                        const size_t min_frames = sample_rate / 50;
                        if (output_frames < min_frames) {
                            std::cerr << "Error: --output-frames must be at least " << min_frames
                                      << " (20 ms at " << sample_rate << " Hz)\n";
                            return 1;
                        }
                        pcm_buffer.assign(output_frames * channels, 0);
                        std::cout << "  Output buffer: " << output_frames << " frames ("
                                  << pcm_buffer.size() * sizeof(int16_t) << " bytes)\n";
                    } else {
                        // 120 ms, the longest packet: multistream streams (mapping family 1,
                        // mono and stereo ones included) decode whole packets
                        constexpr size_t MAX_PACKET_MS = 120;
                        constexpr size_t MS_PER_SECOND = 1000;
                        pcm_buffer.assign(static_cast<size_t>(sample_rate) * MAX_PACKET_MS /
                                              MS_PER_SECOND * channels,
                                          0);
                    }

                    // Create WAV writer with decoder's format
                    wav_writer = new WavWriter(output_file, sample_rate, channels, 16);

                    if (!wav_writer->is_open()) {
                        std::cerr << "Error: Could not create output file: " << output_file << "\n";
                        delete wav_writer;
                        return 1;
                    }
                }

                // Standard C error checking: result != 0 means error
                if (result != 0) {
                    // Multistream decodes whole packets and drops one that doesn't fit, so a
                    // retry can't recover it
                    if (result == micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL &&
                        decoder.get_required_output_buffer_size() > 0) {
                        std::cerr << "Error: a packet needs "
                                  << decoder.get_required_output_buffer_size() / sizeof(int16_t) /
                                         decoder.get_channels()
                                  << " output frames; pass a larger --output-frames\n";
                    }

                    // Error occurred - provide detailed error information
                    std::cerr << "Error at byte position " << total_bytes_consumed << " in file\n";
                    std::cerr << "Decode call #" << decode_calls << ", consumed=" << consumed
                              << ", samples=" << samples << "\n";
                    std::cerr << "Error: Decoding failed with error code: "
                              << static_cast<int>(result);
                    print_error_description(result);
                    std::cerr << "\n";
                    { delete wav_writer; }
                    return 1;
                }

                // Success! Check samples to see if we got samples
                if (samples > 0) {
                    total_packets++;
                    audio_packets++;

                    // Write decoded samples to WAV file
                    if (wav_writer) {
                        if (!wav_writer->write_samples(pcm_buffer.data(), samples)) {
                            std::cerr << "Error: Failed to write samples to WAV file\n";
                            delete wav_writer;
                            return 1;
                        }
                    }
                }

                // If no bytes consumed AND no samples, decoder needs more data - read next chunk
                if (consumed == 0 && samples == 0) {
                    break;  // Exit inner loop, read more from file
                }
            }  // End of inner decode loop
        }  // End of outer file read loop

        // Clean up
        if (wav_writer) {
            std::cout << "\nConversion complete!\n";
            std::cout << "Total decode() calls: " << decode_calls << "\n";
            std::cout << "Total bytes read from file: " << total_bytes_read << "\n";
            std::cout << "Total bytes consumed by decoder: " << total_bytes_consumed << "\n";
            std::cout << "Average bytes per packet: "
                      << (total_bytes_consumed / (total_packets > 0 ? total_packets : 1)) << "\n";
            std::cout << "Total packets decoded: " << total_packets << " (" << audio_packets
                      << " audio packets)\n";
            std::cout << "Total samples written: " << wav_writer->get_samples_written() << "\n";
            std::cout << "Duration: "
                      << (static_cast<double>(wav_writer->get_samples_written()) /
                          static_cast<double>(decoder.get_sample_rate()))
                      << " seconds\n";
            std::cout << "Output file: " << output_file << "\n";

            delete wav_writer;
        } else {
            std::cerr << "Error: No Opus stream found in input file\n";
            return 1;
        }

        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
