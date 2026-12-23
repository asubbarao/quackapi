#pragma once

#include "duckdb/common/typedefs.hpp"

#include "nanoarrow/nanoarrow_ipc.h"

namespace duckdb {

//! How many bytes the compressed buffers of one request body may expand to. It covers the current thread while it is
//! alive; without one, compressed buffers are refused.
class QuackapiArrowDecodeBudget {
public:
	explicit QuackapiArrowDecodeBudget(idx_t bytes);
	~QuackapiArrowDecodeBudget();
	QuackapiArrowDecodeBudget(const QuackapiArrowDecodeBudget &) = delete;
	QuackapiArrowDecodeBudget &operator=(const QuackapiArrowDecodeBudget &) = delete;
};

} // namespace duckdb

//! Called by the vendored nanoarrow (see third_party/nanoarrow/VENDORED.md).
extern "C" {
//! Before it allocates `size` bytes for a decompressed buffer.
ArrowErrorCode QuackapiArrowReserveDecoded(int64_t size, struct ArrowError *error);
ArrowErrorCode QuackapiArrowDecompressZstd(struct ArrowBufferView source, uint8_t *target, int64_t target_size,
                                           struct ArrowError *error);
ArrowErrorCode QuackapiArrowDecompressLz4(struct ArrowBufferView source, uint8_t *target, int64_t target_size,
                                          struct ArrowError *error);
}
