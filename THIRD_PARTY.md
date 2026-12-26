# Third-Party Components & Licenses

## This Repository

This repository's source code is licensed under the **MIT License** ([LICENSE](LICENSE)).

The license covers the source code in this repository only. It grants no rights to *ARMORED CORE for Answer*, *Armored Core 4*, PlayStation 3 system software, decryption keys, or any game data. Users must provide their own legally obtained game copy and firmware files locally.

## Upstream & Bundled Components

| Component | Source | License |
| --- | --- | --- |
| **ACFA-Port** (PS3 static recompilation runtime & RSX/SPU/HLE base) | `SulphurS16/ACFA-Port` | MIT License ([LICENSE](LICENSE)) |
| **AC4-Port** (shared runtime & tooling components) | `SulphurS16/AC4-Port` | MIT License ([LICENSE-AC4](LICENSE-AC4)) |
| **sse2neon** (`third_party/sse2neon`) | `DLTcollab/sse2neon` | MIT License ([third_party/sse2neon/LICENSE](third_party/sse2neon/LICENSE)) |

## Platform Libraries (Linked Dynamically at Runtime, Not Redistributed)

Android NDK / platform runtime libraries: `liblog`, `libandroid`, `libaaudio`, `libz`, `libdl`, `libEGL`, `libGLESv3`.

## Trademark & Copyright Notice

*ARMORED CORE for Answer* is © FromSoftware, Inc. This project is an independent, unofficial technical port and is not affiliated with or endorsed by FromSoftware, Inc., Bandai Namco, or Sony Interactive Entertainment.
