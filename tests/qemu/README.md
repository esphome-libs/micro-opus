# On-target (QEMU) conformance test

Runs the RFC 8251 decoder-conformance vectors on an emulated ESP32-S3 under
`qemu-system-xtensa` to exercise the Xtensa LX7 assembly. The host suite
(`tests/conformance/`) builds with host gcc/clang and never compiles the Xtensa
paths. This firmware is built with xtensa-gcc for `esp32s3`, with
`CONFIG_OPUS_ENABLE_XTENSA_OPTIMIZATIONS` on, so it covers the asm the host suite
cannot:

- `mathops_lx7.c`: `loopnez` float-to-int16 conversion and the range check ahead of soft
  clipping (float build)
- `silk/.../SigProc_FLP_lx7.h`: `round.s` / `float.s` SILK conversions (float build)
- `fixed_lx7.h`: `mulsh` / `clamps` fixed-point multiplies (fixed build)

Decoding never calls `dual_inner_prod()`, the kernel of the fixed-point encoder's pitch
search, so the firmware first checks it against plain C for every pointer alignment, for
lengths 0 to 64, and for the lengths the encoder uses (`main/inner_prod_test.c`; fixed build
only). The vectors don't reach the edges of the range check either, so it is compared with
libopus's C version for values around 1 and 2, infinity, and NaN at every position of short
buffers (`main/limit_check_test.c`; float build only). SILK's resampler, which uses the MAC16
instructions, must match upstream's filter exactly at every pair of rates, where the vectors only
decode at 48 kHz (`main/resampler_test.c`, which the host suite runs too). `compare.sh` fails
if any result is wrong.

There are two build variants, since the ESP32-S3 selects float or fixed at
compile time and the two paths use different assembly:

- **`float`**: the S3 default (`CONFIG_OPUS_FLOATING_POINT=y`).
- **`fixed`** (fixed-point): layers `sdkconfig.fixed.defaults` to set
  `CONFIG_OPUS_FLOATING_POINT=n`. Same target and flash layout, so `run-image.sh`
  and `compare.sh` work the same for both.

Run both to cover both decode paths. CI runs them as a matrix.

## How it works

`opus_compare` can't run on the device: it inflates both signals to float and
builds whole-signal spectral buffers (about 30 MB for a 5 MB vector), and this
build has no PSRAM. So the device decodes and the host compares.

1. On the emulated S3 (`main/qemu_opus_test.cpp`): the 12 `.bit` inputs are baked
   into the app image (`embed_vectors.py` writes `vectors_data.c` at configure
   time; the 16 MB flash and a custom `partitions.csv` make room). Each vector is
   decoded at 1 and 2 channels with `OpusPacketDecoder`, the same framing as
   `tests/conformance/decode_vectors.cpp`. The raw interleaved int16 PCM goes out
   UART1 one frame at a time, so RAM stays flat; the console (UART0) carries only
   per-decode markers (`@@VEC`, `@@END name=... ch=... bytes=... status=ok`).
2. On the host (`compare.sh`): UART1 is routed to a file (`-serial file:`).
   `compare.sh` carves it into per-decode `.sw` files by the `@@END` byte counts,
   then runs a host build of `opus_compare` against the `.dec` references, using
   the same stereo-or-mono accept logic as the host suite. The comparisons run
   in parallel, one per CPU.

### Sharding

Each QEMU process emulates the chip on one host thread, and the float build is
slow under emulation: QEMU runs every Xtensa FP instruction as a softfloat
helper call, so the float decode takes about 3x as long as the fixed one. So
`run-qemu.sh` splits the 24 decodes across several QEMU processes started at
once from the same image (`--shards N`, default one per CPU). `run-image.sh
--shard I/N` writes the shard number into the image's small `shard` data
partition (`partitions.csv`), and the firmware runs only its share, assigned
in a snake order so every shard gets a mix of mono and stereo decodes. An
image without a shard number runs all 24. `compare.sh` takes every shard's log
and fails unless together they cover each decode exactly once.

## Running locally

Needs ESP-IDF (CI builds with v5.5; `idf.py` on `PATH` via
`. "$IDF_PATH/export.sh"`), Espressif's `qemu-system-xtensa`, and a C compiler.
ESP-IDF names a component after its directory, so the checkout must be named
`micro-opus`, the default git clone name. Install QEMU with
`python "$IDF_PATH/tools/idf_tools.py" install qemu-xtensa` (as CI does), then
source `export.sh` again so it is on `PATH`; or install it from
<https://github.com/espressif/qemu/releases> (xtensa-softmmu) into
`~/.espressif/tools/qemu-xtensa/`, or point `QEMU_XTENSA` at the binary. The
build must support `-machine esp32s3` (the Espressif fork, not vanilla Homebrew
QEMU). It runs natively on macOS, Apple Silicon and Intel; no Docker.

```bash
tests/fetch_vectors.sh                     # once: vectors must exist before the build
tests/qemu/run-qemu.sh                     # float build, run under QEMU, compare
tests/qemu/run-qemu.sh --variant fixed     # fixed-point build
tests/qemu/run-qemu.sh --no-build --timeout 900
tests/qemu/run-qemu.sh --shards 1          # one QEMU process running every decode
tests/qemu/run-qemu.sh --pseudostack-size 28672  # float at the smallest stereo decode size
```

Each variant builds in `build/<variant>/` with its own `sdkconfig`, and later runs
build incrementally; delete the directory to pick up a change to the
`sdkconfig.defaults` files. CI builds with the same `idf.py` command in the
`espressif/idf` container, then runs this script with `--no-build`; see
`.github/workflows/qemu-conformance.yml`. `ci.yml` calls it when the on-target build
changes, and adding the `ci-run-qemu` label to a PR runs it once on demand
(`qemu-label.yml`) and on every later push while the label stays.

## Files

| File | Purpose |
|---|---|
| `main/qemu_opus_test.cpp` | Firmware: decode each embedded vector, raw PCM out UART1, markers out UART0 |
| `main/inner_prod_test.c` | Checks the encoder's `dual_inner_prod()` against plain C |
| `main/limit_check_test.c` | Checks the range check ahead of soft clipping against plain C |
| `main/resampler_test.c` | Checks SILK's resampler against upstream's filter |
| `main/embed_vectors.py` | Writes `vectors_data.c` from `tests/vectors/*.bit` at configure time |
| `main/qemu_vectors.h` | Declares the embedded-vector table |
| `partitions.csv` | 12 MB factory app partition to hold the embedded `.bit` inputs, and the `shard` partition |
| `sdkconfig.defaults` | esp32s3, no PSRAM, 16 MB flash, perf optimization (float) |
| `sdkconfig.fixed.defaults` | Fragment layered for the fixed-point variant (`CONFIG_OPUS_FLOATING_POINT=n`) |
| `run-image.sh` | Assemble the flash image (with an optional shard number), run QEMU, capture UART0 to the log and UART1 to `<log>.pcm` |
| `compare.sh` | Carve each `<log>.pcm` by the `@@END` byte counts and run `opus_compare` against the references in parallel |
| `run-qemu.sh` | Local driver: `idf.py` build, then one `run-image.sh` per shard in parallel, then `compare.sh` |

## Transfer channel

The PCM (about 95 MB of raw int16 across the 24 decodes) leaves the chip on its
own UART (UART1, routed to a file with `-serial file:`); the console and markers
stay on UART0. A dedicated binary channel keeps stray ESP-IDF log lines out of
the stream, skips the 4/3 base64 inflation and its encode cost, and runs about
2x faster than base64 over the console VFS. QEMU models both UARTs and routes
each `-serial` to its own backend, so this behaves the same in CI and locally.

Semihosting straight to a host file would be faster still (one host trap per
buffer instead of one MMIO write per byte), but ESP-IDF gates its semihosting VFS
on an attached JTAG debugger (`esp_cpu_dbgr_is_attached()`), which QEMU does not
present, so it is unavailable here. The earlier base64-over-UART0 approach also
worked but moved about 126 MB and was bound by the console UART VFS.
