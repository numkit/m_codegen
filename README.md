# `numkit/m_codegen`

[![License: 0BSD](https://img.shields.io/badge/License-0BSD-blue.svg)](LICENSE)

Type/shape inference, monomorphization, typed lowering IR, pure-`keel` C++20 AOT emitter, and JIT driver for `.m` scripts in NumKit.

## Targets

- `numkit_m_codegen` (`numkit::m_codegen`) — AOT/JIT compiler backend depending on `numkit_m_lang`, `numkit_codegen_core`, and `keel::crypto`.

## Build & Test

```bash
cmake -S . -B build -DNUMKIT_BUILD_TESTS=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

## SAST Tools

[PVS-Studio](https://pvs-studio.com/en/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source) — static analyzer for C, C++, C#, and Java code.
