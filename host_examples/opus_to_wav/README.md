# Ogg Opus to WAV Converter

Converts Ogg Opus files to WAV format using microOpus.

## Building

```bash
mkdir build && cd build
cmake ..
cmake --build .
```

With sanitizers (recommended for development):

```bash
cmake -DENABLE_SANITIZERS=ON ..
cmake --build .
```

## Usage

```bash
./opus_to_wav <input.opus> <output.wav> [--output-frames <n>] [--chunk-size <bytes>]
```

`--output-frames <n>` sets the output buffer to `n` frames instead of 120 ms; it must hold at least
20 ms at the stream's rate (960 frames at 48 kHz), the decoder's minimum, and longer packets are
then output across several calls. Multistream streams (channel mapping family 1) decode whole
packets, so with them it must hold the longest packet. `--chunk-size <bytes>` sets how much input each round feeds.
`test_partial_output.py` checks that the fixtures in `tests/data` decode byte-identically across a
range of both:

```bash
python3 test_partial_output.py --decoder build/opus_to_wav
```

Output shows stream info and conversion progress:

```text
Opus stream info:
  Sample rate: 48000 Hz
  Channels: 2 (stereo)
  Pre-skip: 312 samples

Conversion complete!
Total samples written: 1234567
Output file: music.wav
```

## Supported Formats

- **Input**: Ogg Opus (.opus), mono or stereo
- **Output**: WAV with 16-bit PCM, sample rate and channels preserved from input

## Technical Details

- Reads input in 4KB chunks
- PCM buffer of 120 ms by default, which holds any packet, multistream included
- Automatically handles pre-skip samples
- WAV header updated with final size on completion
