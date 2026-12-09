Socket glue layer for the CANsub library. The core glue layer is presented in the `glue/include/cansub/cansub_socket_glue.h` header and additional helpers are in `glue/include/cansub/cansub_socket_glue_helpers.h`.

Third-party code is placed under the `glue/thirdparty` folder. The main implementation is placed under `glue/src`.

## Coding rules

* Only input from the public FFI is checked for NULL at runtime. Internal code relies on `assert()`.

## Versioning

The glue has a version of its own, `CANSUB_SOCKET_GLUE_VERSION`. The rules for it and for the version of the core are in the [root `CLAUDE.md`](../CLAUDE.md#versioning).

* `glue/CMakeLists.txt` reads the version from the header with a regular expression that expects `#define CANSUB_SOCKET_GLUE_VERSION 0x<hex digits>` on one line. Keep the define in that form, or update the CMake file in the same change.

## Error text (`error` and `error_size`)

Functions that can fail for several reasons (`create()`, `setup()`, `start()`, `open()`) write a human-readable reason into a caller-supplied buffer, passed as the last two arguments `char *error, size_t error_size`. Keep it that way:

* Do not move the error text of a call into the glue context behind a getter. The text belongs to one call, and a stored copy has no safe owner:

  * Two threads may run helpers on the same context at the same time. The helper lock only covers a single request, so their texts would overwrite each other.
  * The I/O thread would become a second writer if the same slot also held transport errors.
  * A getter cannot tell which call a text belongs to, so a late read returns a stale or cleared text.

* A stored error only fits state with a single writer that is set once or describes the connection rather than a call, like `cansub_error()` in the core. A future "why did the transport end" query is such a case, and it gets its own storage, separate from the error text of the helpers.
* Do not bundle `error` and `error_size` with `glue`, `index` and `timeout_ms` into one struct. Only three functions take all five, the timeout differs per call and a shared struct would turn the error buffer into shared state between threads.
* `error` can be NULL if `error_size` is 0. A function that takes the pair always leaves a NUL-terminated text in a non-empty buffer, empty on success.
