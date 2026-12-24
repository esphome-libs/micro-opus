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

// Verifies SILK's interpolating resampler (silk_resampler_phases.patch) against upstream's filter
// loop. The QEMU firmware runs the same check with the Xtensa build.

#include "resampler_test.h"

int main() {
    return resampler_test() == 0 ? 0 : 1;
}
