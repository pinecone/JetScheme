// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#pragma once

#include "error.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>

struct Struct;

using Code = uint64_t;

enum class UnboxedFloatMode : uint8_t
{
	Start,
	StartImm,
	StartI0,
	StartI0Imm,
	Left,
	Right,
	Imm,
	StoreLeft,
	StoreRight,
	StoreImm,
};

struct alignas(8) OP_unboxed_float
{
	uint16_t dst;
	uint16_t a;
	UnboxedFloatMode mode;
	// Register number for register modes; baked atom for constant modes.
	// Loading valid ashf/bandf immediates replaces the atom with a pre-decoded mask/shift.
	uint64_t b;
};
static_assert(sizeof(OP_unboxed_float) == 16);
static_assert(alignof(OP_unboxed_float) == 8);

enum class UnboxedFloatKind : uint8_t
{
	None,
	Binary,
	Unary,
	Comparison,
};

#include "opcodes_gen.h"

#define JET_REPLICATE_N 4
#define JET_REPLICATE(X, name)									   \
	X(name##0, 0) X(name##1, 1) X(name##2, 2) X(name##3, 3)

template <>
struct std::formatter<Opcode> : std::formatter<std::string_view>
{
	std::format_context::iterator format(Opcode opcode, std::format_context& context) const
	{
		unsigned idx{static_cast<unsigned>(opcode)};
		JET_DIE_UNLESS(nullptr, idx < OPCODE_COUNT, "invalid Opcode {}", idx);
		return std::formatter<std::string_view>::format(OPCODE_INFO[idx].name, context);
	}
};

static_assert(OPCODE_COUNT <= 256);
static_assert(sizeof(OPCODE_INFO) / sizeof(OPCODE_INFO[0]) == OPCODE_COUNT);

constexpr UnboxedFloatKind unboxed_float_kind(Opcode opcode)
{
	uint8_t idx{static_cast<uint8_t>(opcode)};
	JET_DIE_UNLESS(nullptr, idx < OPCODE_COUNT, "unknown opcode {}", idx);
	return OPCODE_INFO[idx].unboxed_float_kind;
}

constexpr bool unboxed_float_unary(Opcode opcode)
{
	return unboxed_float_kind(opcode) == UnboxedFloatKind::Unary;
}

constexpr bool unboxed_float_valid(Opcode opcode, UnboxedFloatMode mode)
{
	UnboxedFloatKind kind{unboxed_float_kind(opcode)};
	if (kind == UnboxedFloatKind::None)
	{
		return false;
	}

	switch (mode)
	{
		case UnboxedFloatMode::Start:
		case UnboxedFloatMode::StartI0:
		case UnboxedFloatMode::Left:
			return kind != UnboxedFloatKind::Comparison;
		case UnboxedFloatMode::StartImm:
		case UnboxedFloatMode::StartI0Imm:
		case UnboxedFloatMode::Right:
		case UnboxedFloatMode::Imm:
			return kind == UnboxedFloatKind::Binary;
		case UnboxedFloatMode::StoreLeft:
			return true;
		case UnboxedFloatMode::StoreRight:
		case UnboxedFloatMode::StoreImm:
			return kind != UnboxedFloatKind::Unary;
	}
	return false;
}

struct OP_make_closure_capture
{
	uint8_t src;
	uint16_t idx;
};
static_assert(sizeof(OP_make_closure_capture) == 4);

// Instruction header: 1 word holding the direct-threaded VmOp handler pointer.
// Before load_program patches handlers, the low byte holds the Opcode enum.
constexpr size_t OPCODE_WORDS = 1;

template <typename Instr>
constexpr size_t op_words()
{
	if constexpr (std::is_empty_v<Instr>)
	{
		return 0;
	}
	else
	{
		static_assert(sizeof(Instr) % sizeof(Code) == 0);
		return sizeof(Instr) / sizeof(Code);
	}
}

constexpr size_t clo_capture_words(uint16_t n_captures)
{
	return (static_cast<size_t>(n_captures) * sizeof(OP_make_closure_capture) + sizeof(Code) - 1) / sizeof(Code);
}

inline std::optional<size_t> code_word_index(const Code* begin, size_t n_words, const Code* ptr)
{
	if (begin == nullptr)
	{
		return std::nullopt;
	}
	uintptr_t byte_off{reinterpret_cast<uintptr_t>(ptr) - reinterpret_cast<uintptr_t>(begin)};
	if (byte_off >= n_words * sizeof(Code))
	{
		return std::nullopt;
	}
	return byte_off / sizeof(Code);
}

inline size_t opcode_step(uint8_t op, const Code* operands)
{
	if (static_cast<Opcode>(op) == Opcode::clo)
	{
		const OP_clo* closure{reinterpret_cast<const OP_clo*>(operands)};
		return OPCODE_WORDS + op_words<OP_clo>() + clo_capture_words(closure->n_captures);
	}

	JET_DIE_UNLESS(nullptr, op < OPCODE_COUNT, "unknown opcode {}", op);
	return OPCODE_WORDS + OPCODE_INFO[op].operand_words;
}

// A serialized 64-bit atom operand holds immediate atom bits, or — when it is
// tag-none with the top payload bit set, a pattern unreachable for real atoms
// (see the boxing layout in atom.h) — a constant-pool index that load_program
// replaces with the decoded atom. Nothing reads the pool at runtime.
constexpr uint64_t POOL_REF_FLAG = 0x0000'8000'0000'0000ULL;

constexpr bool is_pool_ref(uint64_t bits)
{
	return (bits >> 48) == 0x7FF8 && (bits & POOL_REF_FLAG) != 0;
}

constexpr uint32_t pool_ref_index(uint64_t bits)
{
	return static_cast<uint32_t>(bits & 0xFFFF'FFFFULL);
}

constexpr uint64_t pool_ref_bits(uint32_t index)
{
	return 0x7FF8'0000'0000'0000ULL | POOL_REF_FLAG | index;
}
