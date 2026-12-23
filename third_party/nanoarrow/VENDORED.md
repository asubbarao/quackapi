The nanoarrow IPC reader implementation is from Apache nanoarrow tag
`apache-arrow-nanoarrow-0.9.0`, source file
https://github.com/apache/arrow-nanoarrow/blob/apache-arrow-nanoarrow-0.9.0/src/nanoarrow/ipc/reader.c.
Its Apache License 2.0 header is preserved in `src/nanoarrow/ipc/reader.c`.

Two files differ from upstream, inside `#if defined(QUACKAPI_ARROW_CODECS)`, which
`CMakeLists.txt` defines:

- `src/nanoarrow/ipc/codecs.c` returns the ZSTD and LZ4 functions of
  `src/quackapi_arrow_codecs.cpp`. Upstream needs the zstd and lz4 libraries.
- `src/nanoarrow/ipc/decoder.c` asks `QuackapiArrowReserveDecoded` before it
  allocates a decompressed buffer, so a small request cannot expand without limit.
