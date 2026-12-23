The C sources in `src/nanoarrow` are from Apache nanoarrow 0.10.0, copied from
`subprojects/arrow-nanoarrow/src/nanoarrow` of its source release on PyPI
(`nanoarrow-0.10.0.tar.gz`). Their Apache License 2.0 headers are preserved.

Three files differ from upstream, inside `#if defined(QUACKAPI_ARROW_CODECS)`, which
`CMakeLists.txt` defines:

- `src/nanoarrow/ipc/codecs.c` returns the ZSTD and LZ4 functions of
  `src/quackapi_arrow_codecs.cpp`. Upstream needs the zstd and lz4 libraries.
- `src/nanoarrow/ipc/decoder.c` asks `QuackapiArrowReserveDecoded` before it
  allocates a decompressed buffer, so a small request cannot expand without limit.
- `src/nanoarrow/ipc/reader.c` compares the length a message claims with the bytes
  that are left before it allocates that length.
