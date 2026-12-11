This is the root folder for the C/C++ SDK for CANsub. The primary goal of the library is to ease the workflow for integrating the CANsub hardware CAN interface into third-party projects or applications, independent of their programming language.

An LLM-friendly overview of the CANsub hardware can be found at:

* [CANsub 2](https://canlogger.csselectronics.com/cansub-docs/cansub2/llms.txt)
* [CANsub 4](https://canlogger.csselectronics.com/cansub-docs/cansub4/llms.txt)

If unable to access the above links, ask the user to provide the all-in-one LLM-friendly offline file instead (`CANsub.2 AI Docs` or `CANsub.4 AI Docs`).

The overview may be out of date. When the overview and the behavior of a device disagree, the device is correct.

## Project layout

```
├── docs                    # Auxiliary documentation.
├── glue                    # Optional socket glue on top of the core library.
├── include
│   └── cansub
│       └── cansub_ffi.h    # The C-API for the CANsub library.
└── src                     # Source code for the core library.
```

Third-party code is the code in the subfolders of `src/thirdparty` and `glue/thirdparty`, one subfolder per library. Files placed directly in these two directories, e.g. `src/thirdparty/CLAUDE.md`, are first-party. First-party code is all other code in this repository: The public header in `include`, the core library in `src/src`, the socket glue in `glue` and the build files. Third-party code keeps its own style and is never changed to follow the rules below.

## Building

The build uses CMake, and all dependencies are included in `src/thirdparty` for the core library and `glue/thirdparty` for the socket glue:

```sh
cmake -S . -B build
cmake --build build -j
```

* This builds a static library that bundles the third-party code (`libcansub.a`, `cansub_static.lib` with MSVC) and a shared library (`libcansub.so`, `cansub.dll` on Windows).
* With the CMake option `CANSUB_BUILD_SOCKET_GLUE` (default ON on Windows and Linux), it also builds the socket glue as a static library (`libcansub_socket_glue.a`) and a shared library (`libcansub_socket_glue_shared.so`). See `glue/README.md`.
* With the CMake option `CANSUB_INSTALL` (default ON), `cmake --install` installs the libraries, the public headers and the CMake package `cansub` (`find_package(cansub)`, the same `cansub::` targets). Public include directories of exported targets are wrapped in `$<BUILD_INTERFACE:...>`, as the install tree has its own.
* Use a build directory of your own. `cmake-build-debug` and `cmake-build-release` belong to the CLion IDE.
* The public headers of the core library and the socket glue must be consumable from C11 and C++11.
* The C code has C11 as the baseline.

## Versioning

The core library and the socket glue each have a version of their own. Both use CalVer with the release date packed as `0xYYYYMMDD`: The year in bits 31-16, the month in bits 15-8 and the day in bits 7-0. E.g. `0x07EA0B09` is 2026-11-09.

* Core: `CANSUB_VERSION` in `include/cansub/cansub_ffi.h`, returned by `cansub_version()`.
* Glue: `CANSUB_SOCKET_GLUE_VERSION` in `glue/include/cansub/cansub_socket_glue.h`, returned by `cansub_socket_glue_version()`. `cansub_socket_glue_core_version()` returns the `CANSUB_VERSION` the glue was built with.

Rules:

* A version is set to the release date as part of a release. Commits between releases leave it unchanged.
* A release that changes the core sets `CANSUB_VERSION` and `CANSUB_VERSION_HEX_STR`. The two must hold the same eight hex digits.
* A release of the core is always a release of the glue as well: Every change of `CANSUB_VERSION` also sets `CANSUB_SOCKET_GLUE_VERSION` to the same date or a later one, even when no glue code changed. A glue binary is built against one core version and no ABI compatibility is guaranteed across core versions, so each glue version must belong to exactly one core version.
* A release that only changes the glue sets `CANSUB_SOCKET_GLUE_VERSION` and leaves `CANSUB_VERSION` unchanged.
* The glue version is therefore never older than the core version. A static assert in the glue header rejects an older one, but it cannot catch a core release on the date of an existing glue version.
* No ABI compatibility is guaranteed across versions of either library. Callers compare `cansub_version()` and `cansub_socket_glue_version()` against the defines of the headers they were built with. Callers without the headers, e.g. bindings that load the libraries at runtime, compare `cansub_socket_glue_core_version()` against `cansub_version()`.
* The three version functions keep the signature `uint32_t f(void)`. Do not merge them or change them to return a struct or take a pointer, as a caller must be able to call them before it knows whether the ABI matches.
* The CMake files read both versions from the headers for the version of the shared libraries. See `include/CLAUDE.md` and `glue/CLAUDE.md` for the form the defines must keep.

## Coding style

* Every first-party file ends with exactly one newline: The last line is terminated, and no empty lines follow it.
* First-party C code has a single exit per function. Set a result variable and leave a `do { ... } while (0);` block with `break` instead of returning early. Clean up and return once, after the block.
* Small functions are exempt from the single exit and may return early.
* Argument NULL checks go first inside the `do { ... } while (0);` block. An early `return` before the block is allowed for these checks only, but not preferred.
* Lines are at most 120 columns. If a function call, declaration or definition does not fit, break after the opening parenthesis and put each argument or parameter on its own line, indented one level (4 spaces) from the start of the statement. The closing parenthesis follows the last argument or parameter, never on a line of its own:

  ```c
  result = cansub_http_response_header_first(
      &stream->upgrade_response,
      data,
      "Sec-WebSocket-Accept",
      tmp,
      sizeof(tmp));
  ```

* `CMakeLists.txt` files are exempt from the 120 column limit.

## Licensing

* The library is MIT licensed, see `LICENSE`. Every first-party source file, including generated ones, starts with an `SPDX-License-Identifier: MIT` comment in the comment syntax of its language.
* Third-party code under `src/thirdparty` keeps its own licenses, and its notices are collected in `THIRD_PARTY_NOTICES.md`. See `src/thirdparty/CLAUDE.md`. The same holds for `glue/thirdparty` and `glue/THIRD_PARTY_NOTICES.md`.

## CLAUDE.md files

* The `CLAUDE.md` files link to sections of each other by the anchor of a headline, e.g. `../CLAUDE.md#versioning`. When a headline in a `CLAUDE.md` file is renamed, removed or moved to another file, scan *all* `CLAUDE.md` files in the repository for links to it and update them in the same change, e.g. with `git grep -n "CLAUDE.md#" -- "*CLAUDE.md"`.

## Library interface

* The library only trusts a single TLS certificate, which is embedded at build time from the file named by the CMake cache variable `CANSUB_ROOT_CERT`. It does not use the system trust store. There should never be a need to change this certificate, as all CANsub devices use the same root certificate.
* The library is built as sans-IO. It handles TLS, HTTP, WebSocket and HDLC framing and CAN frame serialization, but it never touches a socket. The caller or glue code is responsible for the rest, including:

  * Opening the connections and moving bytes between them and the library. The device only supports IPv4, so the connections must use an IPv4 address.
  * Determining if the channels are still open, e.g. via TCP keep-alive.
  * Ensuring the correct port is used.
  * Building and parsing the JSON bodies of REST requests and responses.

* The library uses up to two transport channels at the same time, one per stream, each a TCP connection. This applies over both USB and Ethernet, as the device exposes a network interface over USB using CDC-NCM:

  * The data stream carries the CAN frames over WebSockets.
  * The control stream carries out-of-band control data over an HTTP REST API. It may request a new connection after its previous one ended.
