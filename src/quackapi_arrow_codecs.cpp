#include "quackapi_arrow_codecs.hpp"

#include <cerrno>
#include <cstring>

#include "zstd.h"

namespace duckdb {

namespace {

thread_local int64_t decode_budget = 0;

//! Reads little-endian numbers and never past the end.
struct ByteReader {
	const uint8_t *position;
	const uint8_t *end;

	idx_t Left() const {
		return static_cast<idx_t>(end - position);
	}
	bool Skip(idx_t bytes) {
		if (Left() < bytes) {
			return false;
		}
		position += bytes;
		return true;
	}
	bool Read(uint32_t &value, idx_t bytes) {
		if (Left() < bytes) {
			return false;
		}
		value = 0;
		for (idx_t i = 0; i < bytes; i++) {
			value |= static_cast<uint32_t>(position[i]) << (8 * i);
		}
		position += bytes;
		return true;
	}
	//! The rest of a length that filled its four bits.
	bool ReadLength(idx_t &length) {
		uint32_t next;
		do {
			if (!Read(next, 1)) {
				return false;
			}
			length += next;
		} while (next == 255);
		return true;
	}
};

//! One LZ4 block. A match may reach back into earlier blocks, which lie right before it in `target`.
bool DecompressLz4Block(ByteReader source, uint8_t *target, idx_t target_size, idx_t &written) {
	while (source.Left() > 0) {
		uint32_t token;
		source.Read(token, 1);
		idx_t literals = token >> 4;
		if (literals == 15 && !source.ReadLength(literals)) {
			return false;
		}
		if (source.Left() < literals || target_size - written < literals) {
			return false;
		}
		if (literals > 0) {
			memcpy(target + written, source.position, literals);
			source.position += literals;
			written += literals;
		}
		if (source.Left() == 0) {
			// The last sequence has no match.
			return true;
		}
		uint32_t distance;
		if (!source.Read(distance, 2) || distance == 0 || distance > written) {
			return false;
		}
		idx_t length = token & 15;
		if (length == 15 && !source.ReadLength(length)) {
			return false;
		}
		length += 4;
		if (target_size - written < length) {
			return false;
		}
		if (distance >= length) {
			memcpy(target + written, target + written - distance, length);
		} else {
			// The match overlaps what it writes, which repeats it.
			for (idx_t i = 0; i < length; i++) {
				target[written + i] = target[written + i - distance];
			}
		}
		written += length;
	}
	return true;
}

//! The LZ4 frame format, https://github.com/lz4/lz4/blob/dev/doc/lz4_Frame_format.md. Checksums are skipped: a damaged
//! block still cannot read or write out of bounds, and HTTP runs over TCP.
bool DecompressLz4Frame(ByteReader source, uint8_t *target, idx_t target_size) {
	uint32_t magic, flags, block_descriptor;
	if (!source.Read(magic, 4) || magic != 0x184D2204 || !source.Read(flags, 1) || (flags >> 6) != 1 ||
	    !source.Read(block_descriptor, 1)) {
		return false;
	}
	const bool block_checksum = flags & 0x10;
	const bool content_size = flags & 0x08;
	const bool dictionary = flags & 0x01;
	if (dictionary || !source.Skip((content_size ? 8 : 0) + 1)) {
		return false;
	}
	idx_t written = 0;
	while (true) {
		uint32_t header;
		if (!source.Read(header, 4)) {
			return false;
		}
		if (header == 0) {
			return written == target_size;
		}
		const bool stored = header & 0x80000000U;
		const idx_t size = header & 0x7FFFFFFFU;
		if (source.Left() < size) {
			return false;
		}
		if (stored) {
			if (target_size - written < size) {
				return false;
			}
			memcpy(target + written, source.position, size);
			written += size;
		} else if (!DecompressLz4Block({source.position, source.position + size}, target, target_size, written)) {
			return false;
		}
		if (!source.Skip(size + (block_checksum ? 4 : 0))) {
			return false;
		}
	}
}

} // namespace

QuackapiArrowDecodeBudget::QuackapiArrowDecodeBudget(idx_t bytes) {
	decode_budget = static_cast<int64_t>(bytes);
}

QuackapiArrowDecodeBudget::~QuackapiArrowDecodeBudget() {
	decode_budget = 0;
}

} // namespace duckdb

ArrowErrorCode QuackapiArrowReserveDecoded(int64_t size, struct ArrowError *error) {
	if (size > duckdb::decode_budget) {
		ArrowErrorSet(error, "the data is larger than the request limit once it is decompressed");
		return EFBIG;
	}
	duckdb::decode_budget -= size;
	return NANOARROW_OK;
}

ArrowErrorCode QuackapiArrowDecompressZstd(struct ArrowBufferView source, uint8_t *target, int64_t target_size,
                                           struct ArrowError *error) {
	auto size = duckdb_zstd::ZSTD_decompress(target, static_cast<size_t>(target_size), source.data.data,
	                                         static_cast<size_t>(source.size_bytes));
	if (duckdb_zstd::ZSTD_isError(size) || size != static_cast<size_t>(target_size)) {
		ArrowErrorSet(error, "a ZSTD buffer is damaged");
		return EIO;
	}
	return NANOARROW_OK;
}

ArrowErrorCode QuackapiArrowDecompressLz4(struct ArrowBufferView source, uint8_t *target, int64_t target_size,
                                          struct ArrowError *error) {
	auto data = source.data.as_uint8;
	if (!duckdb::DecompressLz4Frame({data, data + source.size_bytes}, target,
	                                static_cast<duckdb::idx_t>(target_size))) {
		ArrowErrorSet(error, "an LZ4 buffer is damaged");
		return EIO;
	}
	return NANOARROW_OK;
}
