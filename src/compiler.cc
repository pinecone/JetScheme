// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "compiler.h"
#include "error.h"
#include "runtime.h"
#include "vm.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifdef __APPLE__
#include <xlocale.h>
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <locale.h>
#include <stdlib.h>
#endif

struct Compiler;

struct SourceLoc
{
	uint32_t file_id = 0;
	int line = 0;
	int col = 0;

	static SourceLoc none() { return SourceLoc{}; }
};

#define JETC_DIE(db, loc, fmt, ...)																																			 \
	do																																																	 \
	{																																																		 \
		const Compiler& compiler = db;																																	 \
		const SourceLoc& source_loc = loc;																															 \
		JET_DIE_UNLESS(nullptr, source_loc.file_id < compiler.file_table.size(),												 \
									 "compiler: invalid source location");																						 \
		if (source_loc.line != 0)																																				 \
		{																																																 \
			JET_DIE(nullptr, "{}:{}:{}: " fmt, compiler.file_table[source_loc.file_id],					 \
							source_loc.line, source_loc.col __VA_OPT__(, ) __VA_ARGS__);												 \
		}																																																 \
		else																																														 \
		{																																																 \
			JET_DIE(nullptr, fmt __VA_OPT__(, ) __VA_ARGS__);																						 \
		}																																																 \
	} while (0)

#define JETC_DIE_WHEN(db, loc, cond, ...)																																 \
	do																																																			 \
	{																																																				 \
		if (cond) [[unlikely]]																																								\
		{																																																			 \
			JETC_DIE(db, loc, __VA_ARGS__);																																		 \
		}																																																			 \
	} while (0)

#define JETC_DIE_UNLESS(db, loc, cond, ...) JETC_DIE_WHEN(db, loc, !(cond), __VA_ARGS__)

#define JET_TOKEN_KINDS(X) \
	X(LParen) \
	X(RParen) \
	X(Quote) \
	X(Quasiquote) \
	X(Unquote) \
	X(UnquoteSplicing) \
	X(Hash) \
	X(Number) \
	X(String) \
	X(Boolean) \
	X(Character) \
	X(Variable) \
	X(Lambda) \
	X(Define) \
	X(If) \
	X(Set) \
	X(Setf) \
	X(QuoteWord) \
	X(Apply) \
	X(Let) \
	X(LetStar) \
	X(Letrec) \
	X(LetEc) \
	X(LetCoro) \
	X(Begin) \
	X(When) \
	X(Unless) \
	X(Cond) \
	X(And) \
	X(Or) \
	X(Include) \
	X(Dot) \
	X(Eof)

enum class TokenKind : uint8_t
{
#define X(name) name,
	JET_TOKEN_KINDS(X)
#undef X
};

template <>
struct std::formatter<TokenKind> : std::formatter<std::string_view>
{
	std::format_context::iterator format(TokenKind kind, std::format_context& context) const
	{
		switch (kind)
		{
#define X(name) case TokenKind::name: return std::formatter<std::string_view>::format(#name, context);
		JET_TOKEN_KINDS(X)
#undef X
		}
		JET_DIE(nullptr, "invalid TokenKind {}", static_cast<unsigned>(kind));
	}
};

#undef JET_TOKEN_KINDS

struct Token
{
	TokenKind kind;
	std::string_view text;
	SourceLoc loc;
};

template <typename T>
struct Slice
{
	T* data = nullptr;
	uint32_t count = 0;

	T* begin() { return data; }
	T* end() { return data + count; }
	uint32_t size() { return count; }
	bool empty() { return count == 0; }
	T& operator[](uint32_t i) { return data[i]; }
	T& back() { return data[count - 1]; }
};

struct Arena
{
	static constexpr size_t BLOCK_SIZE = 16384;

	struct Block
	{
		char* mem;
		size_t size;
	};

	std::vector<Block> blocks;
	char* ptr = nullptr;
	char* end = nullptr;

	Arena() = default;
	Arena(Arena&) = delete;
	Arena& operator=(Arena&) = delete;

	~Arena()
	{
		for (Block& block : blocks)
		{
			delete[] block.mem;
		}
	}

	void* alloc_raw(size_t size, size_t align)
	{
		uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
		p = (p + align - 1) & ~(align - 1);
		char* aligned = reinterpret_cast<char*>(p);

		if (ptr == nullptr || aligned + size > end)
		{
			size_t block_size = size + align > BLOCK_SIZE ? size + align : BLOCK_SIZE;
			char* mem = new char[block_size];
			blocks.push_back({mem, block_size});
			aligned = mem;
			end = mem + block_size;
		}

		ptr = aligned + size;
		return aligned;
	}

	template <typename T, typename... Args>
	T* alloc(Args&&... args)
	{
		T* p = static_cast<T*>(alloc_raw(sizeof(T), alignof(T)));
		return new (p) T{std::forward<Args>(args)...};
	}

	template <typename T>
	T* alloc_array(size_t count)
	{
		T* p = static_cast<T*>(alloc_raw(sizeof(T) * count, alignof(T)));
		for (size_t i = 0; i < count; ++i)
		{
			new (&p[i]) T{};
		}
		return p;
	}

	std::string_view copy_string(std::string_view src)
	{
		char* p = static_cast<char*>(alloc_raw(src.size() + 1, 1));
		memcpy(p, src.data(), src.size());
		p[src.size()] = '\0';
		return {p, src.size()};
	}

	template <typename T>
	Slice<T> copy_slice(const T* src, uint32_t count)
	{
		T* data = alloc_array<T>(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			data[i] = src[i];
		}
		return {data, count};
	}

	template <typename T>
	Slice<T> copy_slice(const std::vector<T>& src)
	{
		return copy_slice(src.data(), static_cast<uint32_t>(src.size()));
	}

	template <typename T>
	Slice<T> copy_slice(std::initializer_list<T> src)
	{
		return copy_slice(src.begin(), static_cast<uint32_t>(src.size()));
	}
};

struct Expr;

struct UpvalueRef
{
	Expr* owner;
	uint32_t breadth;
};

using ExprId = uint32_t;
constexpr ExprId NO_EXPR = ~uint32_t{0};

constexpr std::string_view RESET_PRIM = "%reset";
constexpr std::string_view CORO_PRIM = "%coro";
constexpr std::string_view REF_HOLE_PRIM = "%ref-hole";
constexpr std::string_view REF_DEFAULT_PRIM = "%ref-default";

#define JET_EXPR_KINDS(X) \
	X(NumberLit) \
	X(StringLit) \
	X(BooleanLit) \
	X(CharacterLit) \
	X(SymbolLit) \
	X(UnknownLit) \
	X(VarRef) \
	X(Call) \
	X(Apply) \
	X(Lambda) \
	X(Define) \
	X(PrimRef) \
	X(SetBang) \
	X(SetRef) \
	X(IterNext) \
	X(If) \
	X(Let) \
	X(Letrec) \
	X(Begin) \
	X(When) \
	X(Unless) \
	X(Cond) \
	X(And) \
	X(Or)

enum class ExprKind : uint8_t
{
#define X(name) name,
	JET_EXPR_KINDS(X)
#undef X
};

template <>
struct std::formatter<ExprKind> : std::formatter<std::string_view>
{
	std::format_context::iterator format(ExprKind kind, std::format_context& context) const
	{
		switch (kind)
		{
#define X(name) case ExprKind::name: return std::formatter<std::string_view>::format(#name, context);
		JET_EXPR_KINDS(X)
#undef X
		}
		JET_DIE(nullptr, "invalid ExprKind {}", static_cast<unsigned>(kind));
	}
};

#undef JET_EXPR_KINDS

struct Expr
{
	ExprKind kind;
	ExprId id;
	SourceLoc loc;

	union
	{
		struct
		{
			std::string_view text;
		} number_lit;
		struct
		{
			std::string_view value;
		} string_lit; // escape-processed
		struct
		{
			bool value;
		} boolean_lit;
		struct
		{
			char value;
		} character_lit;
		struct
		{
			std::string_view name;
		} symbol_lit;
		struct
		{
		} unknown_lit;
		struct
		{
			std::string_view name;
		} var_ref;
		struct
		{
			Expr* proc;
			Slice<Expr*> args;
		} call;
		struct
		{
			Expr* proc;
			Expr* args;
		} apply;
		struct
		{
			Slice<std::string_view> params;
			bool is_variadic;
			Slice<Expr*> body;
			uint32_t slot_count;
			Slice<bool> boxed_locals;
			Slice<bool> reassigned_after_init_locals;
			Slice<UpvalueRef> upvalues;
			std::string_view lambda_name;
		} lambda;
		struct
		{
			std::string_view name;
			Expr* value;
		} define;
		struct
		{
			std::string_view name;
		} prim_ref;
		struct
		{
			std::string_view name;
			Expr* value;
			bool is_init;
		} set_bang;
		struct
		{
			Expr* obj;
			Expr* key;
			Expr* value;
		} set_ref;
		struct
		{
			Expr* cursor;
			Slice<std::string_view> names;
			Expr* consequent;
			Expr* alternate;
			uint32_t slot_base;
			Expr* owner;
		} iter_next;
		struct
		{
			Expr* test;
			Expr* consequent;
			Expr* alternate;
		} if_;
		struct
		{
			Slice<std::string_view> names;
			Slice<Expr*> vals;
			Slice<Expr*> body;
			uint32_t slot_base;
			Expr* owner;
		} let;
		struct
		{
			Slice<Expr*> body;
		} begin;
		struct
		{
			Expr* test;
			Slice<Expr*> body;
		} when;
		struct
		{
			Expr* test;
			Slice<Expr*> body;
		} unless;
		struct
		{
			Slice<Expr*> clauses;
		} cond;
		struct
		{
			Slice<Expr*> exprs;
		} and_;
		struct
		{
			Slice<Expr*> exprs;
		} or_;
	};

	Expr() : kind{ExprKind::UnknownLit}, id{NO_EXPR}, loc{}, unknown_lit{} {}
};

struct Program
{
	Slice<Expr*> forms;
};

inline bool is_delimiter(char c)
{
	return c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '(' || c == ')' || c == '"' ||
				 c == ';' || c == '`' || c == ',';
}

// A struct form's constructor is also the name its type is bound to in the primitive Env.
struct HashForm
{
	std::string_view prefix;
	const char* constructor;
	bool is_struct_type;
	bool is_key_value;
};

inline constexpr HashForm HASH_FORMS[] = {
	{.prefix = "#", .constructor = "vector", .is_struct_type = false, .is_key_value = false},
	{.prefix = "#u8", .constructor = "bytevector", .is_struct_type = false, .is_key_value = false},
	{.prefix = "#tuple", .constructor = "tuple", .is_struct_type = true, .is_key_value = false},
	{.prefix = "#hashset", .constructor = "hashset", .is_struct_type = true, .is_key_value = false},
	{.prefix = "#hashmap", .constructor = "hashmap", .is_struct_type = true, .is_key_value = true},
};

inline const HashForm* find_hash_form(std::string_view prefix)
{
	for (const HashForm& form : HASH_FORMS)
	{
		if (form.prefix == prefix)
		{
			return &form;
		}
	}
	return nullptr;
}

inline bool is_struct_constructor(std::string_view name)
{
	for (const HashForm& form : HASH_FORMS)
	{
		if (form.is_struct_type && name == form.constructor)
		{
			return true;
		}
	}
	return false;
}

inline int hex_digit_value(char digit)
{
	if (digit >= '0' && digit <= '9')
	{
		return digit - '0';
	}
	if (digit >= 'a' && digit <= 'f')
	{
		return digit - 'a' + 10;
	}
	if (digit >= 'A' && digit <= 'F')
	{
		return digit - 'A' + 10;
	}
	return -1;
}

inline void append_utf8(std::string& out, uint32_t code)
{
	if (code < 0x80)
	{
		out += static_cast<char>(code);
	}
	else if (code < 0x800)
	{
		out += static_cast<char>(0xC0 | (code >> 6));
		out += static_cast<char>(0x80 | (code & 0x3F));
	}
	else if (code < 0x10000)
	{
		out += static_cast<char>(0xE0 | (code >> 12));
		out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (code & 0x3F));
	}
	else
	{
		out += static_cast<char>(0xF0 | (code >> 18));
		out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
		out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (code & 0x3F));
	}
}

inline bool is_ident_start(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '!' || c == '$' || c == '%' || c == '&' ||
				 c == '*' || c == '/' || c == ':' || c == '<' || c == '=' || c == '>' || c == '?' || c == '^' ||
				 c == '_' || c == '~' || c == '-' || c == '.';
}

inline bool is_ident_cont(char c)
{
	return is_ident_start(c) || (c >= '0' && c <= '9') || c == '+' || c == '@';
}

static const locale_t C_LOCALE = newlocale(LC_NUMERIC_MASK, "C", nullptr);

static double number_lit_value(std::string_view text)
{
	// NumberLit text is arena-interned by the lexer/parser (copy_string), so
	// text.data() is NUL-terminated.
	return strtod_l(text.data(), nullptr, C_LOCALE);
}

struct ResolvedBinding
{
	Expr* lambda;
	size_t breadth;

	bool operator==(const ResolvedBinding&) const = default;
};

template <typename T>
T get(const std::vector<T>& values, size_t idx)
{
	return idx < values.size() ? values[idx] : T{};
}

template <typename T>
void set(std::vector<T>& values, size_t idx, const T& value)
{
	if (values.size() <= idx)
	{
		values.resize(idx + 1);
	}
	values[idx] = value;
}

static uint64_t binding_key(ResolvedBinding binding)
{
	return (static_cast<uint64_t>(binding.lambda->id) << 32) | static_cast<uint32_t>(binding.breadth);
}

struct OrderedNameSet
{
	std::vector<std::string_view> ordered;
	std::unordered_set<std::string_view> seen;

	bool insert(std::string_view name)
	{
		if (!seen.insert(name).second)
		{
			return false;
		}
		ordered.push_back(name);
		return true;
	}
};

struct Compiler
{
	std::string source;
	std::string filename;
	std::string_view prelude;
	std::vector<std::string> file_table;
	Arena arena;
	CompileFlags flags_;

	std::optional<std::vector<Token>> tokens_;
	std::optional<Program> ast_;
	// Counter used by both parse() and expand-time desugaring so synthesized
	// Expr nodes get unique IDs the binding/tail caches can index by.
	uint32_t next_expr_id_ = 0;
	std::vector<Token>& tokens();
	Program& ast();

	Expr* make_expr(SourceLoc loc, ExprKind kind);
	Expr* make_boolean_lit(SourceLoc loc, bool val);
	Expr* expand(Expr* expr);
	Expr* expand_let(Expr* expr);
	Expr* expand_letrec(Expr* expr);
	Expr* expand_begin(Expr* expr);
	Slice<Expr*> hoist_defines_in_body(SourceLoc loc, Slice<Expr*> body);
	Expr* rewrite_define_in(Expr* expr, OrderedNameSet& names);
	OrderedNameSet toplevel_names_;

	using AnfBindings = std::vector<std::pair<std::string_view, Expr*>>;
	Expr* compute_anf(Expr* expr);
	Expr* anf_atomize(Expr* expr, AnfBindings& bindings);
	Expr* anf_wrap(AnfBindings& bindings, Expr* body);
	std::string_view gensym();
	void verify_anf(Expr* expr);
	uint32_t gensym_counter_ = 0;

	std::vector<ResolvedBinding> bindings_;
	std::vector<bool> tail_cache_;
	std::unordered_map<uint64_t, uint32_t> binding_use_counts_;

	// Compile-time chain of enclosing lambdas during binding resolution.
	// Index 0 is a synthesized toplevel lambda whose names are the program's
	// top-level defines, so binding lookup and codegen can treat the program
	// uniformly as one big nested lambda.
	std::vector<Expr*> lambdas_;
	std::vector<std::unordered_map<std::string_view, size_t>> lambda_name_index_;
	Expr* toplevel_lambda_ = nullptr;

	std::vector<Expr*> all_lambdas_;
	std::vector<bool> intrinsic_callee_;

	struct LambdaBindings
	{
		std::vector<UpvalueRef> upvalues;
		std::unordered_set<uint64_t> upvalue_keys;
		std::vector<bool> captured;
		std::vector<bool> captured_before_init;
		std::vector<bool> is_initialized;
		std::vector<bool> reassigned_after_init;
		std::vector<Expr*> bound_init;

		bool needs_shared_storage(size_t slot) const
		{
			// Parameters and ordinary let bindings have no explicit initialization write.
			return get(reassigned_after_init, slot)
					 || (get(captured_before_init, slot) && get(is_initialized, slot));
		}
	};
	std::unordered_map<Expr*, LambdaBindings> lambda_bindings_;

	std::vector<bool> definitely_assigned_refs_;
	void compute_definite_assignment(Program& program);
	bool definitely_assigned(Expr* ref);

	ResolvedBinding binding(Expr* expr);
	bool is_tail(Expr* expr);
	bool is_self_tail_call(Expr* call, Expr* current);
	bool is_intrinsic_callee(Expr* call, Expr* current);
	void collect_intrinsic_callees(Expr* expr, Expr* current);
	std::optional<ResolvedBinding> lookup_name(std::string_view name);
	void push_lambda_scope(Expr* lambda, std::span<const std::string_view> names);
	void pop_lambda_scope();
	bool prim_binding_lowerable(Expr* ref, std::string_view prim);
	struct PrimLowering
	{
		enum class Kind { None, Unary, Arith, Ref };
		Kind kind{};
		Opcode op{};
		Opcode op_imm{};
	};
	PrimLowering prim_call_lowering(Expr* call);
	void record_ref(ResolvedBinding binding);
	void record_set(ResolvedBinding binding, bool is_init, Expr* value);
	void collect_binding_uses(Program& program);
	void collect_binding_uses_in(Expr* expr);
	uint32_t binding_use_count(Expr* owner, uint32_t breadth);
	bool binding_used(Expr* owner, uint32_t breadth);
	void run_optimization_passes(Program& program);
	void compute_binding_addresses(Program& program);
	void compute_binding_addresses_in(Expr* expr);
	void recompute_lambda_bindings(Program& program);
	void recompute_lambda_bindings_in(Expr* expr);
	void freeze_lambda(Expr* lambda);
	void collect_tail_calls(Program& program);
	void collect_tail_calls(Expr* expr, bool in_tail);

	struct OpSelection
	{
		Opcode op;
		union
		{
			struct { uint16_t addr; } var;		 // register / upvalue idx of ref/set
			struct { uint16_t upvalue_idx; } call_ic_slot;
			struct { uint16_t idx; } call_ic_atom;
		} u;
	};
	std::vector<std::optional<OpSelection>> selected_ops_;
	std::unordered_map<uint32_t, Expr*> branch_fusions_;
	std::unordered_map<uint32_t, Expr*> control_tests_;
	std::unordered_set<uint64_t> control_test_bindings_;
	bool is_or_self_ref(Expr* if_expr);
	void run_op_selection(Program& program);
	void select_ops_in(Expr* expr, Expr* current);
	void select_call_op(Expr* expr, Expr* current);
	void collect_branch_fusion_facts(Program& program);
	void select_branch_fusions();
	void select_field_op(Expr* expr, Expr* current, Expr* receiver, Expr* key, Opcode reg_op, Opcode imm_op);
	void select_var_op(Expr* expr, Expr* current, bool is_set);

	void run_anf_inline(Program& program);
	void run_binarize(Program& program);
	void run_lambda_lift(Program& program);

	Bytecode compile();
};

inline char decode_char_literal(Compiler& db, SourceLoc loc, std::string_view body)
{
	if (body.size() == 1)
	{
		return body[0];
	}
	struct Named
	{
		std::string_view name;
		char value;
	};
	static constexpr Named names[] = {
		{"alarm",			0x07},
		{"backspace", 0x08},
		{"delete",		0x7F},
		{"escape",		0x1B},
		{"newline",		0x0A},
		{"null",			0x00},
		{"return",		0x0D},
		{"space",			0x20},
		{"tab",				0x09},
	};
	for (Named named : names)
	{
		if (named.name == body)
		{
			return named.value;
		}
	}
	JETC_DIE(db, loc, "unknown character name '#\\{}'", body);
}

static std::vector<Token> lex(Compiler& db, IPort* port, uint32_t file_id);

namespace
{

	struct LexState
	{
		IPort* port;
		Compiler& db;
		uint32_t file_id = 0;
		int line = 1;
		int col = 1;
		bool read_mode = false;
		std::vector<Token> tokens{};
		Token pending_{};

		LexState(IPort* p, Compiler& compiler, uint32_t fid) : port{p}, db{compiler}, file_id{fid}
		{
		}

		TokenKind classify_token_text(std::string_view text)
		{
			return read_mode ? TokenKind::Variable : classify_ident(text);
		}

		bool at_end() { return port->eof(); }
		char peek() { return at_end() ? '\0' : port->peek_byte(); }

		char advance()
		{
			char character = port->read_byte();
			if (character == '\n')
			{
				++line;
				col = 1;
			}
			else
			{
				++col;
			}
			return character;
		}

		SourceLoc loc() { return {file_id, line, col}; }

		void skip_whitespace_and_comments()
		{
			while (!at_end())
			{
				char character = peek();
				if (character == ' ' || character == '\t' || character == '\n' || character == '\r')
				{
					advance();
				}
				else if (character == ';')
				{
					while (!at_end() && peek() != '\n')
					{
						advance();
					}
				}
				else
				{
					break;
				}
			}
		}

		void emit(SourceLoc loc, TokenKind kind, std::string_view text) { pending_ = {kind, text, loc}; }

		std::string_view intern(const std::string& buf) { return db.arena.copy_string(buf); }

		void lex_string()
		{
			SourceLoc start = loc();
			std::string buf;
			buf += advance();
			while (!at_end() && peek() != '"')
			{
				if (peek() == '\\')
				{
					buf += advance();
				}
				if (!at_end())
				{
					buf += advance();
				}
			}
			if (!at_end())
			{
				buf += advance();
			}
			emit(start, TokenKind::String, intern(buf));
		}

		void lex_hash()
		{
			SourceLoc start = loc();
			std::string buf;
			buf += advance();

			if (at_end())
			{
				emit(start, TokenKind::Hash, intern(buf));
				return;
			}

			switch (peek())
			{
				case '\\':
					buf += advance();
					if (!at_end())
					{
						char first = advance();
						buf += first;
						if (std::isalpha(static_cast<unsigned char>(first)))
						{
							while (std::isalpha(static_cast<unsigned char>(peek())))
							{
								buf += advance();
							}
						}
					}
					emit(start, TokenKind::Character, intern(buf));
					break;

				case 'x':
					advance();
					buf.clear();
					if (!at_end() && (peek() == '+' || peek() == '-'))
					{
						buf += advance();
					}
					buf += "0x";
					JETC_DIE_UNLESS(
						db,
						loc(),
						!at_end() && ((peek() >= '0' && peek() <= '9') ||
													(peek() >= 'a' && peek() <= 'f') ||
													(peek() >= 'A' && peek() <= 'F')),
						"invalid hexadecimal literal"
						);
					while (!at_end() && ((peek() >= '0' && peek() <= '9') ||
															 (peek() >= 'a' && peek() <= 'f') ||
															 (peek() >= 'A' && peek() <= 'F')))
					{
						buf += advance();
					}
					emit(start, TokenKind::Number, intern(buf));
					break;

				case '(':
					// Leave the '(' in the stream; it lexes as LParen next.
					emit(start, TokenKind::Hash, intern(buf));
					break;

				default:
					finish_hash(start, buf);
			}
		}

		void finish_hash(SourceLoc start, std::string& buf)
		{
			while (!at_end() && std::isalnum(static_cast<unsigned char>(peek())))
			{
				buf += advance();
			}
			if ((buf == "#t" || buf == "#f") && is_delimiter(peek()))
			{
				emit(start, TokenKind::Boolean, intern(buf));
				return;
			}
			JETC_DIE_UNLESS(db, loc(), find_hash_form(buf) && peek() == '(', "invalid # syntax");
			emit(start, TokenKind::Hash, intern(buf));
		}

		void finish_ident(SourceLoc start, std::string& buf)
		{
			while (!at_end() && is_ident_cont(peek()))
			{
				buf += advance();
			}
			std::string_view text = intern(buf);
			emit(start, classify_token_text(text), text);
		}

		void finish_number(SourceLoc start, std::string& buf)
		{
			// peek() is on the first digit; buf may already hold a sign.
			char first = advance();
			buf += first;

			if (first == '0' && !at_end() && peek() == 'x')
			{
				buf += advance();
				while (!at_end() && ((peek() >= '0' && peek() <= '9') ||
														 (peek() >= 'a' && peek() <= 'f') ||
														 (peek() >= 'A' && peek() <= 'F')))
				{
					buf += advance();
				}
				emit(start, TokenKind::Number, intern(buf));
				return;
			}

			while (!at_end() && peek() >= '0' && peek() <= '9')
			{
				buf += advance();
			}
			if (!at_end() && peek() == '.')
			{
				buf += advance();
				while (!at_end() && peek() >= '0' && peek() <= '9')
				{
					buf += advance();
				}
			}
			if (!at_end() && (peek() == 'e' || peek() == 'E'))
			{
				buf += advance();
				if (!at_end() && (peek() == '+' || peek() == '-'))
				{
					buf += advance();
				}
				size_t digits_start = buf.size();
				while (!at_end() && peek() >= '0' && peek() <= '9')
				{
					buf += advance();
				}
				JETC_DIE_UNLESS(db, start, buf.size() > digits_start, "exponent requires at least one digit");
			}
			emit(start, TokenKind::Number, intern(buf));
		}

		void lex_number_or_ident()
		{
			SourceLoc start = loc();
			std::string buf;
			char character = peek();

			if (character == '+' || character == '-')
			{
				buf += advance();
				if (at_end() || is_delimiter(peek()))
				{
					std::string_view text = intern(buf);
					emit(start, classify_token_text(text), text);
					return;
				}
				if (peek() >= '0' && peek() <= '9')
				{
					finish_number(start, buf);
					return;
				}
				finish_ident(start, buf);
				return;
			}

			if (character >= '0' && character <= '9')
			{
				finish_number(start, buf);
				return;
			}

			if (is_ident_start(character))
			{
				finish_ident(start, buf);
				return;
			}

			JETC_DIE(db, loc(), "unexpected character '{:c}'", character);
		}

		TokenKind classify_ident(std::string_view text)
		{
			struct Keyword
			{
				std::string_view name;
				TokenKind kind;
			};
			static constexpr Keyword keywords[] = {
				{"lambda",	TokenKind::Lambda},
				{"define",	TokenKind::Define},
				{"if",			TokenKind::If},
				{"set!",		TokenKind::Set},
				{"setf!",		TokenKind::Setf},
				{"quote",		TokenKind::QuoteWord},
				{"apply",		TokenKind::Apply},
				{"let",			TokenKind::Let},
				{"let*",		TokenKind::LetStar},
				{"letrec",	TokenKind::Letrec},
				{"letrec*", TokenKind::Letrec},
				{"let/ec",	TokenKind::LetEc},
				{"let/coro", TokenKind::LetCoro},
				{"begin",		TokenKind::Begin},
				{"when",		TokenKind::When},
				{"unless",	TokenKind::Unless},
				{"cond",		TokenKind::Cond},
				{"and",			TokenKind::And},
				{"or",			TokenKind::Or},
				{"include", TokenKind::Include},
			};
			for (Keyword keyword : keywords)
			{
				if (keyword.name == text)
				{
					return keyword.kind;
				}
			}
			return TokenKind::Variable;
		}

		Token next_token()
		{
			skip_whitespace_and_comments();
			if (at_end())
			{
				return {TokenKind::Eof, {}, loc()};
			}

			char character = peek();
			SourceLoc loc = this->loc();

			switch (character)
			{
				case '(':
					advance();
					emit(loc, TokenKind::LParen, intern(std::string{character}));
					break;

				case ')':
					advance();
					emit(loc, TokenKind::RParen, intern(std::string{character}));
					break;

				case '\'':
					advance();
					emit(loc, TokenKind::Quote, intern(std::string{character}));
					break;

				case '`':
					advance();
					emit(loc, TokenKind::Quasiquote, intern(std::string{character}));
					break;

				case ',':
					advance();
					if (!at_end() && peek() == '@')
					{
						advance();
						emit(loc, TokenKind::UnquoteSplicing, intern(std::string{",@"}));
					}
					else
					{
						emit(loc, TokenKind::Unquote, intern(std::string{character}));
					}
					break;

				case '"':
					lex_string();
					break;

				case '#':
					lex_hash();
					break;

				case '.':
					advance();
					if (at_end() || is_delimiter(peek()))
					{
						emit(loc, TokenKind::Dot, intern(std::string{character}));
					}
					else
					{
						std::string buf{character};
						finish_ident(loc, buf);
					}
					break;

				default:
					lex_number_or_ident();
					break;
			}

			return pending_;
		}

		void lex_all()
		{
			while (true)
			{
				Token token = next_token();
				tokens.push_back(token);
				if (token.kind == TokenKind::Eof)
				{
					break;
				}
			}
		}
	};

	struct ParseState
	{
		std::span<Token> tokens;
		size_t pos = 0;
		LexState* stream_lex = nullptr;
		Token la_;
		bool la_valid_ = false;
		Token current_;

		Compiler& db;
		std::vector<Expr*> scratch{};

		Token& peek()
		{
			if (stream_lex)
			{
				if (!la_valid_)
				{
					la_ = stream_lex->next_token();
					la_valid_ = true;
				}
				return la_;
			}
			return tokens[pos];
		}

		bool at_end() { return peek().kind == TokenKind::Eof; }

		Token& advance()
		{
			if (stream_lex)
			{
				peek();
				current_ = la_;
				la_valid_ = false;
				return current_;
			}
			Token& t = tokens[pos];
			if (t.kind != TokenKind::Eof)
			{
				++pos;
			}
			return t;
		}

		void expect(TokenKind kind)
		{
			if (peek().kind != kind)
			{
				JETC_DIE(db, peek().loc, "expected token {}, got {}", kind, peek().kind);
			}
			advance();
		}

		std::string_view expect_identifier(const char* what)
		{
			JETC_DIE_UNLESS(db, peek().loc, peek().kind == TokenKind::Variable, "expected identifier for {}",
											what);
			return advance().text;
		}

		Expr* make_expr(SourceLoc loc, ExprKind kind)
		{
			Expr* expr = db.arena.alloc<Expr>();
			expr->kind = kind;
			expr->id = db.next_expr_id_++;
			expr->loc = loc;
			return expr;
		}

		Slice<Expr*> make_slice(std::vector<Expr*>& vec) { return db.arena.copy_slice(vec); }

		Slice<std::string_view> make_string_slice(std::vector<std::string_view>& vec)
		{
			return db.arena.copy_slice(vec);
		}

		std::string_view process_string_escapes(SourceLoc loc, std::string_view raw)
		{
			std::string_view inner = raw.substr(1, raw.size() - 2);

			if (inner.find('\\') == std::string_view::npos)
			{
				return inner;
			}

			std::string result;
			result.reserve(inner.size());

			for (size_t i = 0; i < inner.size(); ++i)
			{
				if (inner[i] != '\\')
				{
					result += inner[i];
					continue;
				}

				JETC_DIE_WHEN(db, loc, i + 1 == inner.size(), "trailing '\\' in string");
				++i;

				switch (inner[i])
				{
					case '\\':
						result += '\\';
						break;
					case '"':
						result += '"';
						break;
					case '|':
						result += '|';
						break;
					case 'a':
						result += '\a';
						break;
					case 'b':
						result += '\b';
						break;
					case 'n':
						result += '\n';
						break;
					case 'r':
						result += '\r';
						break;
					case 't':
						result += '\t';
						break;
					case 'x':
						append_utf8(result, parse_hex_escape(loc, inner, i));
						break;
					default:
						JETC_DIE_UNLESS(db, loc, skip_line_continuation(inner, i),
														"unknown string escape '\\{:c}'", inner[i]);
						break;
				}
			}

			return db.arena.copy_string(result);
		}

		uint32_t parse_hex_escape(SourceLoc loc, std::string_view inner, size_t& i)
		{
			size_t first = i + 1;
			size_t end = inner.find(';', first);
			JETC_DIE_WHEN(
				db,
				loc,
				end == std::string_view::npos || end == first,
				"'\\x' escape needs hex digits and a ';'"
				);

			uint32_t code = 0;
			for (size_t at = first; at < end; ++at)
			{
				int value = hex_digit_value(inner[at]);
				JETC_DIE_WHEN(db, loc, value < 0, "'\\x' escape has a non-hex digit '{:c}'", inner[at]);
				code = code * 16 + static_cast<uint32_t>(value);
				JETC_DIE_WHEN(db, loc, code > 0x10FFFF, "'\\x' escape is above U+10FFFF");
			}

			JETC_DIE_WHEN(db, loc, code >= 0xD800 && code <= 0xDFFF, "'\\x' escape is a UTF-16 surrogate");

			i = end;
			return code;
		}

		bool skip_line_continuation(std::string_view inner, size_t& i)
		{
			size_t at = i;
			while (at < inner.size() && (inner[at] == ' ' || inner[at] == '\t'))
			{
				++at;
			}
			if (at == inner.size() || inner[at] != '\n')
			{
				return false;
			}
			++at;
			while (at < inner.size() && (inner[at] == ' ' || inner[at] == '\t'))
			{
				++at;
			}

			i = at - 1;
			return true;
		}

		Expr* parse_expr()
		{
			Token& tok = peek();

			switch (tok.kind)
			{
				case TokenKind::Number:
				{
					Expr* e = make_expr(tok.loc, ExprKind::NumberLit);
					e->number_lit.text = advance().text;
					return e;
				}
				case TokenKind::String:
				{
					Expr* e = make_expr(tok.loc, ExprKind::StringLit);
					e->string_lit.value = process_string_escapes(tok.loc, advance().text);
					return e;
				}
				case TokenKind::Boolean:
				{
					Expr* e = make_expr(tok.loc, ExprKind::BooleanLit);
					e->boolean_lit.value = (advance().text.back() == 't');
					return e;
				}
				case TokenKind::Character:
				{
					Expr* e = make_expr(tok.loc, ExprKind::CharacterLit);
					std::string text = std::string{advance().text};
					std::string_view body{text.data() + 2, text.size() - 2};
					e->character_lit.value = decode_char_literal(db, tok.loc, body);
					return e;
				}
				case TokenKind::Variable:
				{
					Expr* e = make_expr(tok.loc, ExprKind::VarRef);
					e->var_ref.name = advance().text;
					return e;
				}
				case TokenKind::Quote:
				{
					advance();
					return parse_datum();
				}
				case TokenKind::Quasiquote:
				{
					advance();
					return parse_quasiquote(1);
				}
				case TokenKind::Hash:
					return parse_hash_form(0);
				case TokenKind::LParen:
					return parse_paren_form();
				default:
					JETC_DIE(db, tok.loc, "unexpected token");
			}
		}

		Expr* parse_paren_form()
		{
			SourceLoc loc = peek().loc;
			expect(TokenKind::LParen);
			Token& head = peek();

			if (head.kind == TokenKind::Variable)
			{
				if (head.text == "%prim")
				{
					return parse_prim(loc);
				}
				if (head.text == "$file")
				{
					return parse_dollar_file(loc);
				}
				if (head.text == "$line")
				{
					return parse_dollar_loc_field(loc, loc.line);
				}
				if (head.text == "$col")
				{
					return parse_dollar_loc_field(loc, loc.col);
				}
				if (head.text == "$check")
				{
					return parse_dollar_check(loc);
				}
				if (head.text == "%if/next!")
				{
					return parse_if_next(loc);
				}
				if (head.text == "quasiquote")
				{
					advance();
					Expr* e = parse_quasiquote(1);
					expect(TokenKind::RParen);
					return e;
				}
			}

			switch (head.kind)
			{
				case TokenKind::Lambda:
					return parse_lambda(loc);
				case TokenKind::Define:
					return parse_define(loc);
				case TokenKind::If:
					return parse_if(loc);
				case TokenKind::Set:
					return parse_set_bang(loc);
				case TokenKind::Setf:
					return parse_setf_bang(loc);
				case TokenKind::Apply:
					return parse_apply(loc);
				case TokenKind::QuoteWord:
					return parse_quote_form(loc);
				case TokenKind::Let:
					return parse_let_form(loc, ExprKind::Let);
				case TokenKind::LetStar:
					return parse_let_star(loc);
				case TokenKind::Letrec:
					return parse_let_form(loc, ExprKind::Letrec);
				case TokenKind::LetEc:
					return parse_let_ec(loc);
				case TokenKind::LetCoro:
					return parse_let_coro(loc);
				case TokenKind::Begin:
					return parse_begin(loc);
				case TokenKind::When:
					return parse_when(loc);
				case TokenKind::Unless:
					return parse_unless(loc);
				case TokenKind::Cond:
					return parse_cond(loc);
				case TokenKind::And:
					return parse_and(loc);
				case TokenKind::Or:
					return parse_or(loc);
				case TokenKind::Include:
					return parse_include(loc);
				default:
					return parse_call(loc);
			}
		}

		Expr* parse_lambda(SourceLoc loc)
		{
			advance();

			std::vector<std::string_view> params;
			bool is_variadic = false;

			if (peek().kind == TokenKind::LParen)
			{
				advance();
				while (peek().kind == TokenKind::Variable)
				{
					params.push_back(advance().text);
				}
				expect(TokenKind::RParen);
			}
			else if (peek().kind == TokenKind::Variable)
			{
				params.push_back(advance().text);
				is_variadic = true;
			}
			else
			{
				JETC_DIE(db, loc, "expected formals");
			}

			std::vector<Expr*> body;
			while (peek().kind != TokenKind::RParen)
			{
				body.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::Lambda);
			e->lambda.params = make_string_slice(params);
			e->lambda.is_variadic = is_variadic;
			e->lambda.body = make_slice(body);
			e->lambda.lambda_name = {};
			return e;
		}

		Expr* parse_define(SourceLoc loc)
		{
			advance();

			if (peek().kind == TokenKind::LParen)
			{
				// (define (f arg ...) body ...)
				//	 ==> (define f (lambda (arg ...) body ...))
				advance();
				std::string_view name = expect_identifier("define");

				std::vector<std::string_view> params;
				while (peek().kind == TokenKind::Variable)
				{
					params.push_back(advance().text);
				}
				expect(TokenKind::RParen);

				std::vector<Expr*> body;
				while (peek().kind != TokenKind::RParen)
				{
					body.push_back(parse_expr());
				}
				expect(TokenKind::RParen);

				Expr* lam = make_expr(loc, ExprKind::Lambda);
				lam->lambda.params = make_string_slice(params);
				lam->lambda.is_variadic = false;
				lam->lambda.body = make_slice(body);
				lam->lambda.lambda_name = name;

				Expr* e = make_expr(loc, ExprKind::Define);
				e->define.name = name;
				e->define.value = lam;
				return e;
			}

			std::string_view name = expect_identifier("define");
			Expr* value = parse_expr();
			expect(TokenKind::RParen);

			if (value->kind == ExprKind::Lambda && value->lambda.lambda_name.empty())
			{
				value->lambda.lambda_name = name;
			}

			Expr* e = make_expr(loc, ExprKind::Define);
			e->define.name = name;
			e->define.value = value;
			return e;
		}

		Expr* parse_prim(SourceLoc loc)
		{
			advance();
			if (peek().kind != TokenKind::String)
			{
				JETC_DIE(db, loc, "%prim expects a string literal");
			}
			std::string_view name = process_string_escapes(loc, advance().text);
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::PrimRef);
			e->prim_ref.name = name;
			return e;
		}

		Expr* parse_if(SourceLoc loc)
		{
			advance();
			Expr* test = parse_expr();
			Expr* consequent = parse_expr();
			Expr* alternate = nullptr;
			if (peek().kind != TokenKind::RParen)
			{
				alternate = parse_expr();
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::If);
			e->if_.test = test;
			e->if_.consequent = consequent;
			e->if_.alternate = alternate;
			return e;
		}

		Expr* parse_set_bang(SourceLoc loc)
		{
			advance();

			std::string_view name = expect_identifier("set!");
			Expr* value = parse_expr();
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::SetBang);
			e->set_bang.name = name;
			e->set_bang.value = value;
			e->set_bang.is_init = false;
			return e;
		}

		Expr* parse_setf_bang(SourceLoc loc)
		{
			advance();

			Expr* obj = parse_expr();
			Expr* key = parse_expr();
			Expr* value = parse_expr();
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::SetRef);
			e->set_ref.obj = obj;
			e->set_ref.key = key;
			e->set_ref.value = value;
			return e;
		}

		Expr* parse_if_next(SourceLoc loc)
		{
			advance();
			expect(TokenKind::LParen);
			expect(TokenKind::LParen);
			std::vector<std::string_view> names;
			while (peek().kind == TokenKind::Variable)
			{
				names.push_back(advance().text);
			}
			expect(TokenKind::RParen);
			Expr* cursor = parse_expr();
			expect(TokenKind::RParen);
			JETC_DIE_UNLESS(
				db,
				loc,
				names.size() == 1 || names.size() == 2,
				"if/next! expects one or two output names"
				);
			Expr* consequent = parse_expr();
			Expr* alternate = nullptr;
			if (peek().kind != TokenKind::RParen)
			{
				alternate = parse_expr();
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::IterNext);
			e->iter_next.cursor = cursor;
			e->iter_next.names = make_string_slice(names);
			e->iter_next.consequent = consequent;
			e->iter_next.alternate = alternate;
			return e;
		}

		Expr* parse_apply(SourceLoc loc)
		{
			advance();
			Expr* proc = parse_expr();
			Expr* args = parse_expr();
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::Apply);
			e->apply.proc = proc;
			e->apply.args = args;
			return e;
		}

		Expr* parse_quote_form(SourceLoc loc)
		{
			advance();
			Expr* datum = parse_datum();
			expect(TokenKind::RParen);
			return datum;
		}

		Expr* make_prim_call(SourceLoc loc, std::string_view name, std::initializer_list<Expr*> call_args)
		{
			Expr* prim = make_expr(loc, ExprKind::PrimRef);
			prim->prim_ref.name = name;
			std::vector<Expr*> args{call_args};
			Expr* call = make_expr(loc, ExprKind::Call);
			call->call.proc = prim;
			call->call.args = make_slice(args);
			return call;
		}

		Expr* parse_call(SourceLoc loc)
		{
			Expr* proc = parse_expr();
			std::vector<Expr*> args;
			while (peek().kind != TokenKind::RParen)
			{
				if (peek().kind == TokenKind::Variable && peek().text == ":default")
				{
					advance();
					if (proc->kind != ExprKind::VarRef || proc->var_ref.name != "ref")
					{
						JETC_DIE(db, loc, "':default' is only valid in a ref call");
					}
					JETC_DIE_WHEN(db, loc, args.size() < 2, "ref with ':default' needs a receiver and a key");
					Expr* fallback = parse_expr();
					expect(TokenKind::RParen);

					// Each inner step propagates the hole and the last step
					// replaces it with the fallback, so a miss at any step of the key
					// path yields the default.
					Expr* acc = args[0];
					for (size_t i = 1; i + 1 < args.size(); ++i)
					{
						acc = make_prim_call(loc, REF_HOLE_PRIM, {acc, args[i]});
					}
					return make_prim_call(loc, REF_DEFAULT_PRIM, {acc, args.back(), fallback});
				}
				args.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::Call);
			e->call.proc = proc;
			e->call.args = make_slice(args);
			return e;
		}

		// (let/ec k ((a v) ...) body ...)
		//	 ==> (%reset (lambda (k) (let ((a v) ...) body ...)))
		// (let/coro yield ((a v) ...) body ...)
		//	 ==> (%coro (lambda (yield) (let ((a v) ...) body ...)))
		// The body must be a real lambda: `reset` and `coro` give it a frame of its own,
		// so tail calls inside it reuse that frame instead of the one holding the form.
		Expr* parse_let_control(SourceLoc loc, std::string_view prim, const char* form_name,
														const char* binding_name)
		{
			advance();

			std::string_view bound_name = expect_identifier(form_name);
			expect(TokenKind::LParen);

			std::vector<std::string_view> names;
			std::vector<Expr*> vals;
			while (peek().kind != TokenKind::RParen)
			{
				expect(TokenKind::LParen);
				names.push_back(expect_identifier(binding_name));
				vals.push_back(parse_expr());
				expect(TokenKind::RParen);
			}
			expect(TokenKind::RParen);

			std::vector<Expr*> body;
			while (peek().kind != TokenKind::RParen)
			{
				body.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* inner = make_expr(loc, ExprKind::Let);
			inner->let.names = make_string_slice(names);
			inner->let.vals = make_slice(vals);
			inner->let.body = make_slice(body);

			std::vector<std::string_view> params{bound_name};
			std::vector<Expr*> lambda_body{inner};
			Expr* lam = make_expr(loc, ExprKind::Lambda);
			lam->lambda.params = make_string_slice(params);
			lam->lambda.is_variadic = false;
			lam->lambda.lambda_name = form_name;
			lam->lambda.body = make_slice(lambda_body);

			Expr* proc = make_expr(loc, ExprKind::PrimRef);
			proc->prim_ref.name = prim;

			std::vector<Expr*> args{lam};
			Expr* e = make_expr(loc, ExprKind::Call);
			e->call.proc = proc;
			e->call.args = make_slice(args);
			return e;
		}

		Expr* parse_let_ec(SourceLoc loc)
		{
			return parse_let_control(loc, RESET_PRIM, "let/ec", "let/ec binding");
		}

		Expr* parse_let_coro(SourceLoc loc)
		{
			return parse_let_control(loc, CORO_PRIM, "let/coro", "let/coro binding");
		}

		Expr* parse_let_form(SourceLoc loc, ExprKind kind)
		{
			advance();

			std::string_view loop_name;
			if (kind == ExprKind::Let && peek().kind == TokenKind::Variable)
			{
				loop_name = advance().text;
			}

			expect(TokenKind::LParen);

			std::vector<std::string_view> names;
			std::vector<Expr*> vals;
			while (peek().kind != TokenKind::RParen)
			{
				expect(TokenKind::LParen);
				names.push_back(expect_identifier("let binding"));
				vals.push_back(parse_expr());
				expect(TokenKind::RParen);
			}
			expect(TokenKind::RParen);

			std::vector<Expr*> body;
			while (peek().kind != TokenKind::RParen)
			{
				body.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			if (loop_name.empty())
			{
				Expr* e = make_expr(loc, kind);
				e->let.names = make_string_slice(names);
				e->let.vals = make_slice(vals);
				e->let.body = make_slice(body);
				return e;
			}

			// Named let: (let f ((x v) ...) body ...)
			//	 ==> (letrec ((f (lambda (x ...) body ...))) (f v ...))
			Expr* lam = make_expr(loc, ExprKind::Lambda);
			lam->lambda.params = make_string_slice(names);
			lam->lambda.is_variadic = false;
			lam->lambda.body = make_slice(body);
			lam->lambda.lambda_name = loop_name;

			Expr* var = make_expr(loc, ExprKind::VarRef);
			var->var_ref.name = loop_name;

			Expr* call = make_expr(loc, ExprKind::Call);
			call->call.proc = var;
			call->call.args = make_slice(vals);

			std::vector<std::string_view> rec_names{loop_name};
			std::vector<Expr*> rec_vals{lam};
			std::vector<Expr*> rec_body{call};

			Expr* e = make_expr(loc, ExprKind::Letrec);
			e->let.names = make_string_slice(rec_names);
			e->let.vals = make_slice(rec_vals);
			e->let.body = make_slice(rec_body);
			return e;
		}

		// (let* ((x v) binding ...) body ...)
		//	 ==> (let ((x v)) (let* (binding ...) body ...))
		// (let* () body ...) ==> (let () body ...)
		Expr* parse_let_star(SourceLoc loc)
		{
			advance();
			expect(TokenKind::LParen);

			std::vector<std::string_view> names;
			std::vector<Expr*> vals;
			while (peek().kind != TokenKind::RParen)
			{
				expect(TokenKind::LParen);
				names.push_back(expect_identifier("let* binding"));
				vals.push_back(parse_expr());
				expect(TokenKind::RParen);
			}
			expect(TokenKind::RParen);

			std::vector<Expr*> body;
			while (peek().kind != TokenKind::RParen)
			{
				body.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			if (names.empty())
			{
				Expr* e = make_expr(loc, ExprKind::Let);
				e->let.names = make_string_slice(names);
				e->let.vals = make_slice(vals);
				e->let.body = make_slice(body);
				return e;
			}

			Expr* inner = nullptr;
			for (size_t i = names.size(); i-- > 0;)
			{
				Expr* let_expr = make_expr(loc, ExprKind::Let);
				std::vector<std::string_view> let_names{names[i]};
				std::vector<Expr*> let_values{vals[i]};
				let_expr->let.names = make_string_slice(let_names);
				let_expr->let.vals = make_slice(let_values);
				if (inner == nullptr)
				{
					let_expr->let.body = make_slice(body);
				}
				else
				{
					std::vector<Expr*> b{inner};
					let_expr->let.body = make_slice(b);
				}
				inner = let_expr;
			}
			return inner;
		}

		Expr* parse_begin(SourceLoc loc)
		{
			advance();
			std::vector<Expr*> body;
			while (peek().kind != TokenKind::RParen)
			{
				body.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::Begin);
			e->begin.body = make_slice(body);
			return e;
		}

		Expr* parse_when(SourceLoc loc)
		{
			advance();
			Expr* test = parse_expr();
			std::vector<Expr*> body;
			while (peek().kind != TokenKind::RParen)
			{
				body.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::When);
			e->when.test = test;
			e->when.body = make_slice(body);
			return e;
		}

		Expr* parse_unless(SourceLoc loc)
		{
			advance();
			Expr* test = parse_expr();
			std::vector<Expr*> body;
			while (peek().kind != TokenKind::RParen)
			{
				body.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::Unless);
			e->unless.test = test;
			e->unless.body = make_slice(body);
			return e;
		}

		Expr* parse_cond(SourceLoc loc)
		{
			advance();
			std::vector<Expr*> clauses;
			while (peek().kind != TokenKind::RParen)
			{
				SourceLoc clause_loc = peek().loc;
				expect(TokenKind::LParen);
				clauses.push_back(parse_expr());
				std::vector<Expr*> body;
				while (peek().kind != TokenKind::RParen)
				{
					body.push_back(parse_expr());
				}
				expect(TokenKind::RParen);
				if (body.size() == 1)
				{
					clauses.push_back(body[0]);
				}
				else
				{
					Expr* begin_e = make_expr(clause_loc, ExprKind::Begin);
					begin_e->begin.body = make_slice(body);
					clauses.push_back(begin_e);
				}
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::Cond);
			e->cond.clauses = make_slice(clauses);
			return e;
		}

		Expr* parse_and(SourceLoc loc)
		{
			advance();
			std::vector<Expr*> exprs;
			while (peek().kind != TokenKind::RParen)
			{
				exprs.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::And);
			e->and_.exprs = make_slice(exprs);
			return e;
		}

		Expr* parse_or(SourceLoc loc)
		{
			advance();
			std::vector<Expr*> exprs;
			while (peek().kind != TokenKind::RParen)
			{
				exprs.push_back(parse_expr());
			}
			expect(TokenKind::RParen);

			Expr* e = make_expr(loc, ExprKind::Or);
			e->or_.exprs = make_slice(exprs);
			return e;
		}

		// (include "path")
		//	 ==> (begin form ...) over the forms parsed out of path
		// The included text gets its own file_id, so error positions name that file.
		Expr* parse_include(SourceLoc loc)
		{
			advance();
			if (peek().kind != TokenKind::String)
			{
				JETC_DIE(db, loc, "include expects a string path");
			}
			std::string_view raw_path = advance().text;
			expect(TokenKind::RParen);

			std::string_view raw_inc_path = process_string_escapes(loc, raw_path);

			std::string path{raw_inc_path};
			if (path[0] != '/')
			{
				std::string& parent = db.file_table[loc.file_id];
				if (size_t slash = parent.rfind('/'); slash != std::string::npos)
				{
					path = parent.substr(0, slash + 1) + path;
				}
			}

			FILE* f = fopen(path.c_str(), "rb");
			if (!f)
			{
				JETC_DIE(db, loc, "cannot open '{}'", path);
			}
			std::string source;
			char read_buf[4096];
			size_t len;
			while ((len = fread(read_buf, 1, sizeof(read_buf), f)) > 0)
			{
				source.append(read_buf, len);
			}
			fclose(f);

			uint32_t file_id = static_cast<uint32_t>(db.file_table.size());
			db.file_table.push_back(std::string{path});
			char* source_copy = static_cast<char*>(db.arena.alloc_raw(source.size() + 1, 1));
			memcpy(source_copy, source.data(), source.size());
			source_copy[source.size()] = '\0';
			std::string_view source_view{source_copy, source.size()};

			IPortMem inc_port{source_view};
			std::vector<Token> inc_tokens = lex(db, &inc_port, file_id);

			ParseState inc_state{
				.tokens = inc_tokens,
				.la_ = {},
				.current_ = {},
				.db = db,
			};
			std::vector<Expr*> forms;
			while (!inc_state.at_end())
			{
				forms.push_back(inc_state.parse_expr());
			}
			Expr* e = make_expr(loc, ExprKind::Begin);
			e->begin.body = make_slice(forms);
			return e;
		}

		// ($file) ==> "the path of the file being parsed"
		Expr* parse_dollar_file(SourceLoc loc)
		{
			advance();
			expect(TokenKind::RParen);
			Expr* e = make_expr(loc, ExprKind::StringLit);
			e->string_lit.value = db.arena.copy_string(db.file_table[loc.file_id]);
			return e;
		}

		Expr* make_number_lit(SourceLoc loc, int val)
		{
			Expr* expr = make_expr(loc, ExprKind::NumberLit);
			expr->number_lit.text = db.arena.copy_string(std::format("{}", val));
			return expr;
		}

		// ($line) ==> the line of the form, ($col) ==> its column
		Expr* parse_dollar_loc_field(SourceLoc loc, int val)
		{
			advance();
			expect(TokenKind::RParen);
			return make_number_lit(loc, val);
		}

		// ($check expr) ==> (%check expr "file" line col)
		Expr* parse_dollar_check(SourceLoc loc)
		{
			advance();
			Expr* test = parse_expr();
			expect(TokenKind::RParen);

			Expr* check_ref = make_expr(loc, ExprKind::VarRef);
			check_ref->var_ref.name = db.arena.copy_string("%check");

			Expr* file_lit = make_expr(loc, ExprKind::StringLit);
			file_lit->string_lit.value = db.arena.copy_string(db.file_table[loc.file_id]);

			std::vector<Expr*> args{
				test,
				file_lit,
				make_number_lit(loc, loc.line),
				make_number_lit(loc, loc.col),
			};

			Expr* e = make_expr(loc, ExprKind::Call);
			e->call.proc = check_ref;
			e->call.args = make_slice(args);
			return e;
		}

		static bool is_symbol_token(TokenKind k)
		{
			switch (k)
			{
				case TokenKind::Variable:
				case TokenKind::Lambda:
				case TokenKind::Define:
				case TokenKind::If:
				case TokenKind::Set:
				case TokenKind::Setf:
				case TokenKind::QuoteWord:
				case TokenKind::Apply:
				case TokenKind::Let:
				case TokenKind::LetStar:
				case TokenKind::Letrec:
				case TokenKind::LetEc:
				case TokenKind::LetCoro:
				case TokenKind::Begin:
				case TokenKind::When:
				case TokenKind::Unless:
				case TokenKind::Cond:
				case TokenKind::And:
				case TokenKind::Or:
				case TokenKind::Include:
					return true;
				default:
					return false;
			}
		}

		Expr* make_symbol(SourceLoc loc, std::string_view name)
		{
			Expr* e = make_expr(loc, ExprKind::SymbolLit);
			e->symbol_lit.name = name;
			return e;
		}

		Expr* make_call(SourceLoc loc, std::string_view proc, std::vector<Expr*> args)
		{
			Expr* proc_ref = make_expr(loc, ExprKind::VarRef);
			proc_ref->var_ref.name = db.arena.copy_string(proc);

			Expr* e = make_expr(loc, ExprKind::Call);
			e->call.proc = proc_ref;
			e->call.args = make_slice(args);
			return e;
		}

		// (list 'tag inner): the reader form of a nested quasiquote level, rebuilt as data.
		Expr* make_tagged_datum(SourceLoc loc, const char* tag, Expr* inner)
		{
			return make_call(loc, "list", {make_symbol(loc, db.arena.copy_string(tag)), inner});
		}

		static const char* reader_tag_name(TokenKind k)
		{
			switch (k)
			{
				case TokenKind::Quote:
					return "quote";
				case TokenKind::Quasiquote:
					return "quasiquote";
				case TokenKind::Unquote:
					return "unquote";
				default:
					return "unquote-splicing";
			}
		}

		Expr* parse_datum()
		{
			Token& tok = peek();

			switch (tok.kind)
			{
				case TokenKind::Number:
				case TokenKind::String:
				case TokenKind::Boolean:
				case TokenKind::Character:
					return parse_expr();

				case TokenKind::Quote:
				case TokenKind::Quasiquote:
				case TokenKind::Unquote:
				case TokenKind::UnquoteSplicing:
				{
					SourceLoc qloc = advance().loc;
					return make_tagged_datum(qloc, reader_tag_name(tok.kind), parse_datum());
				}

				case TokenKind::LParen:
					return parse_quoted_list();

				case TokenKind::Hash:
					return parse_hash_form(0);

				default:
					JETC_DIE_UNLESS(db, tok.loc, is_symbol_token(tok.kind), "unexpected token in datum");
					return make_symbol(tok.loc, advance().text);
			}
		}

		struct QqItem
		{
			Expr* value;
			bool splice;
		};

		static bool has_splice(std::vector<QqItem>& items)
		{
			for (QqItem& item : items)
			{
				if (item.splice)
				{
					return true;
				}
			}
			return false;
		}

		std::vector<Expr*> item_values(std::vector<QqItem>& items)
		{
			std::vector<Expr*> values;
			for (QqItem& item : items)
			{
				values.push_back(item.value);
			}
			return values;
		}

		// Builds the template right to left so a dotted tail and splices compose:
		// spliced segments become (append seg rest), plain ones (cons val rest).
		Expr* build_qq_list(SourceLoc loc, std::vector<QqItem>& items, Expr* tail)
		{
			if (!tail && !has_splice(items))
			{
				return make_call(loc, "list", item_values(items));
			}

			Expr* result = tail ? tail : make_call(loc, "list", {});
			for (size_t i = items.size(); i-- > 0;)
			{
				result = make_call(loc, items[i].splice ? "append" : "cons", {items[i].value, result});
			}
			return result;
		}

		// A nested unquote is rebuilt as data. Its operand may itself splice, and then
		// the values land in the rebuilt form's tail: ,,@(list 1 2) is (unquote 1 2).
		Expr* parse_qq_reconstruct(SourceLoc loc, const char* tag, int depth)
		{
			if (depth == 1 && peek().kind == TokenKind::UnquoteSplicing)
			{
				advance();
				return make_call(loc, "cons", {make_symbol(loc, db.arena.copy_string(tag)), parse_expr()});
			}
			return make_tagged_datum(loc, tag, parse_quasiquote(depth));
		}

		// (unquote e), (unquote-splicing e) and (quasiquote t) mean exactly what the
		// reader marks mean; the caller has already consumed the opening paren.
		Expr* parse_qq_word_form(SourceLoc loc, int depth, bool* splice)
		{
			if (peek().kind != TokenKind::Variable)
			{
				return nullptr;
			}
			std::string_view word = peek().text;
			bool splicing = word == "unquote-splicing";
			bool unquoting = word == "unquote";
			bool nesting = word == "quasiquote";
			if (!splicing && !unquoting && !nesting)
			{
				return nullptr;
			}
			advance();

			Expr* result = nullptr;
			if (nesting)
			{
				result = make_tagged_datum(loc, "quasiquote", parse_quasiquote(depth + 1));
			}
			else if (depth == 1)
			{
				JETC_DIE_UNLESS(db, loc, !splicing || splice, "unquote-splicing outside of a list template");
				if (splicing)
				{
					*splice = true;
				}
				result = parse_expr();
			}
			else
			{
				result = parse_qq_reconstruct(loc, splicing ? "unquote-splicing" : "unquote", depth - 1);
			}
			expect(TokenKind::RParen);
			return result;
		}

		Expr* parse_qq_after_lparen(SourceLoc loc, int depth, bool* splice)
		{
			if (Expr* word = parse_qq_word_form(loc, depth, splice))
			{
				return word;
			}
			std::vector<QqItem> items;
			Expr* tail = nullptr;
			parse_items(depth, items, tail);
			expect(TokenKind::RParen);
			return build_qq_list(loc, items, tail);
		}

		// depth 0 is plain quoted data: no level to count, so nothing evaluates.
		Expr* parse_element(int depth)
		{
			return depth == 0 ? parse_datum() : parse_quasiquote(depth);
		}

		void parse_items(int depth, std::vector<QqItem>& items, Expr*& tail)
		{
			while (peek().kind != TokenKind::RParen)
			{
				if (peek().kind == TokenKind::Dot)
				{
					advance();
					JETC_DIE_UNLESS(db, peek().loc, !items.empty(), "dotted pair needs a head");
					tail = parse_element(depth);
					JETC_DIE_UNLESS(
						db,
						peek().loc,
						peek().kind == TokenKind::RParen,
						"extra tokens after dot in dotted pair"
						);
					return;
				}
				if (depth == 1 && peek().kind == TokenKind::UnquoteSplicing)
				{
					advance();
					items.push_back({parse_expr(), true});
					continue;
				}
				if (depth > 0 && peek().kind == TokenKind::LParen)
				{
					SourceLoc loc = advance().loc;
					bool splice = false;
					Expr* value = parse_qq_after_lparen(loc, depth, &splice);
					items.push_back({value, splice});
					continue;
				}
				items.push_back({parse_element(depth), false});
			}
		}

		// #(v ...) ==> (vector v ...), one call per HASH_FORMS entry
		// A splice among the elements makes it (apply vector <elements built as a list>).
		Expr* parse_hash_form(int depth)
		{
			const HashForm* form = find_hash_form(peek().text);
			SourceLoc loc = advance().loc;
			JETC_DIE_UNLESS(db, loc, form, "invalid # syntax");
			expect(TokenKind::LParen);

			std::vector<QqItem> items;
			Expr* tail = nullptr;
			parse_items(depth, items, tail);
			expect(TokenKind::RParen);
			JETC_DIE_UNLESS(db, loc, !tail, "dotted tail in a {} literal", form->constructor);

			if (has_splice(items))
			{
				Expr* e = make_expr(loc, ExprKind::Apply);
				e->apply.proc = make_expr(loc, ExprKind::VarRef);
				e->apply.proc->var_ref.name = db.arena.copy_string(form->constructor);
				e->apply.args = build_qq_list(loc, items, nullptr);
				return e;
			}
			if (form->is_key_value)
			{
				JETC_DIE_UNLESS(
					db,
					loc,
					items.size() % 2 == 0,
					"{} literal needs an even number of elements",
					form->constructor
					);
			}
			return make_call(loc, form->constructor, item_values(items));
		}

		// `t ==> the code that rebuilds t, where ,e evaluates e and ,@e splices it in.
		// Only depth 1 evaluates: a nested quasiquote raises the depth, and its own
		// unquotes are rebuilt as data.
		Expr* parse_quasiquote(int depth)
		{
			Token& tok = peek();
			SourceLoc loc = tok.loc;

			switch (tok.kind)
			{
				case TokenKind::Unquote:
					advance();
					if (depth == 1)
					{
						return parse_expr();
					}
					return parse_qq_reconstruct(loc, "unquote", depth - 1);

				case TokenKind::UnquoteSplicing:
					JETC_DIE_UNLESS(db, loc, depth > 1, "unquote-splicing outside of a list template");
					advance();
					return parse_qq_reconstruct(loc, "unquote-splicing", depth - 1);

				case TokenKind::Quasiquote:
					advance();
					return make_tagged_datum(loc, "quasiquote", parse_quasiquote(depth + 1));

				case TokenKind::Quote:
					advance();
					return make_tagged_datum(loc, "quote", parse_quasiquote(depth));

				case TokenKind::LParen:
					advance();
					return parse_qq_after_lparen(loc, depth, nullptr);

				case TokenKind::Hash:
					return parse_hash_form(depth);

				default:
					return parse_datum();
			}
		}

		// '(d ...) ==> (list d ...)
		// '(d . t) ==> (cons d 't)
		Expr* parse_quoted_list()
		{
			SourceLoc loc = peek().loc;
			expect(TokenKind::LParen);

			std::vector<QqItem> items;
			Expr* tail = nullptr;
			parse_items(0, items, tail);
			expect(TokenKind::RParen);
			return build_qq_list(loc, items, tail);
		}

	};

}

static std::vector<Token> lex(Compiler& db, IPort* port, uint32_t file_id)
{
	LexState state{port, db, file_id};
	state.lex_all();
	return std::move(state.tokens);
}

std::vector<Token>& Compiler::tokens()
{
	if (file_table.empty())
	{
		file_table.push_back(filename);
	}
	if (!tokens_)
	{
		IPortMem port{source};
		tokens_ = lex(*this, &port, 0);
	}
	return *tokens_;
}

Program& Compiler::ast()
{
	if (!ast_)
	{
		if (file_table.empty())
		{
			file_table.push_back(filename);
		}
		std::vector<Expr*> forms;
		auto&& parse = [&](std::vector<Token>& toks)
		{
			ParseState state{
				.tokens = toks,
				.la_ = {},
				.current_ = {},
				.db = *this,
			};
			while (!state.at_end())
			{
				forms.push_back(state.parse_expr());
			}
		};
		if (!prelude.empty())
		{
			uint32_t file_id = static_cast<uint32_t>(file_table.size());
			file_table.push_back("<prelude>");
			IPortMem port{prelude};
			std::vector<Token> prelude_tokens = lex(*this, &port, file_id);
			parse(prelude_tokens);
		}
		parse(tokens());
		ast_ = Program{arena.copy_slice(forms)};
		for (uint32_t i = 0; i < ast_->forms.size(); ++i)
		{
			ast_->forms[i] = expand(ast_->forms[i]);
		}
		// The loader pre-allocates one slot per collected toplevel name from the
		// bytecode header before any code runs.
		for (uint32_t i = 0; i < ast_->forms.size(); ++i)
		{
			ast_->forms[i] = rewrite_define_in(ast_->forms[i], toplevel_names_);
		}
		for (uint32_t i = 0; i < ast_->forms.size(); ++i)
		{
			ast_->forms[i] = compute_anf(ast_->forms[i]);
			verify_anf(ast_->forms[i]);
		}
		toplevel_lambda_ = make_expr({}, ExprKind::Lambda);
		toplevel_lambda_->lambda.params = {};
		toplevel_lambda_->lambda.is_variadic = false;
		toplevel_lambda_->lambda.body = {};
		toplevel_lambda_->lambda.lambda_name = {};
		compute_binding_addresses(*ast_);
		recompute_lambda_bindings(*ast_);
		run_optimization_passes(*ast_);
		run_op_selection(*ast_);
	}
	return *ast_;
}

ResolvedBinding Compiler::binding(Expr* expr)
{
	ast();

	if (bindings_[expr->id].lambda != nullptr)
	{
		return bindings_[expr->id];
	}

	JETC_DIE(*this, expr->loc, "unresolved binding");
}

bool Compiler::is_tail(Expr* expr)
{
	ast();
	return tail_cache_[expr->id];
}

Expr* Compiler::make_expr(SourceLoc loc, ExprKind kind)
{
	Expr* e = arena.alloc<Expr>();
	e->kind = kind;
	e->id = next_expr_id_++;
	e->loc = loc;
	return e;
}

Expr* Compiler::make_boolean_lit(SourceLoc loc, bool val)
{
	Expr* expr = make_expr(loc, ExprKind::BooleanLit);
	expr->boolean_lit.value = val;
	return expr;
}

template <typename F>
static void walk_children(Compiler& db, Expr* expr, F&& f)
{
	switch (expr->kind)
	{
		case ExprKind::NumberLit:
		case ExprKind::StringLit:
		case ExprKind::BooleanLit:
		case ExprKind::CharacterLit:
		case ExprKind::SymbolLit:
		case ExprKind::UnknownLit:
		case ExprKind::VarRef:
		case ExprKind::PrimRef:
			break;

		case ExprKind::Call:
			f(expr->call.proc);
			for (Expr*& arg : expr->call.args)
			{
				f(arg);
			}
			break;

		case ExprKind::Apply:
			f(expr->apply.proc);
			f(expr->apply.args);
			break;

		case ExprKind::Lambda:
			for (Expr*& form : expr->lambda.body)
			{
				f(form);
			}
			break;

		case ExprKind::Let:
			for (Expr*& val : expr->let.vals)
			{
				f(val);
			}
			for (Expr*& form : expr->let.body)
			{
				f(form);
			}
			break;

		case ExprKind::SetBang:
			f(expr->set_bang.value);
			break;

		case ExprKind::SetRef:
			f(expr->set_ref.obj);
			f(expr->set_ref.key);
			f(expr->set_ref.value);
			break;

		case ExprKind::IterNext:
			f(expr->iter_next.cursor);
			f(expr->iter_next.consequent);
			if (expr->iter_next.alternate)
			{
				f(expr->iter_next.alternate);
			}
			break;

		case ExprKind::If:
			f(expr->if_.test);
			f(expr->if_.consequent);
			if (expr->if_.alternate)
			{
				f(expr->if_.alternate);
			}
			break;

		default:
			JETC_DIE(db, expr->loc, "walk_children: unhandled ExprKind {} (not ANF?)", expr->kind);
	}
}

Expr* Compiler::expand(Expr* expr)
{
	switch (expr->kind)
	{
		case ExprKind::Let:
			return expand_let(expr);

		case ExprKind::Letrec:
			return expand_letrec(expr);

		case ExprKind::Begin:
			return expand_begin(expr);

		case ExprKind::When:
		case ExprKind::Unless:
		{
			// (when test body ...)		==> (if test (begin body ...))
			// (unless test body ...) ==> (if test <void> (begin body ...))
			bool is_when = expr->kind == ExprKind::When;
			Expr* test = expand(is_when ? expr->when.test : expr->unless.test);
			Expr* begin_e = make_expr(expr->loc, ExprKind::Begin);
			begin_e->begin.body = is_when ? expr->when.body : expr->unless.body;
			begin_e = expand_begin(begin_e);

			Expr* if_e = make_expr(expr->loc, ExprKind::If);
			if_e->if_.test = test;
			if_e->if_.consequent = is_when ? begin_e : make_expr(expr->loc, ExprKind::UnknownLit);
			if_e->if_.alternate = is_when ? nullptr : begin_e;
			return if_e;
		}

		case ExprKind::And:
		{
			// (and e1 e ...)
			//	 ==> (if e1 (and e ...) #f)
			// (and) is #t and (and e) is e.
			Slice<Expr*>& exprs = expr->and_.exprs;
			if (exprs.empty())
			{
				return make_boolean_lit(expr->loc, true);
			}
			if (exprs.size() == 1)
			{
				return expand(exprs[0]);
			}

			Expr* result = expand(exprs[exprs.size() - 1]);
			for (int i = exprs.size() - 2; i >= 0; --i)
			{
				Expr* if_e = make_expr(exprs[i]->loc, ExprKind::If);
				if_e->if_.test = expand(exprs[i]);
				if_e->if_.consequent = result;
				if_e->if_.alternate = make_boolean_lit(expr->loc, false);
				result = if_e;
			}
			return result;
		}

		case ExprKind::Or:
		{
			// (or e1 e ...)
			//	 ==> (let ((t e1)) (if t t (or e ...)))
			// (or) is #f and (or e) is e. The temp returns a true test value without
			// evaluating e1 twice.
			Slice<Expr*>& exprs = expr->or_.exprs;
			if (exprs.empty())
			{
				return make_boolean_lit(expr->loc, false);
			}
			if (exprs.size() == 1)
			{
				return expand(exprs[0]);
			}

			Expr* result = expand(exprs[exprs.size() - 1]);
			for (int i = exprs.size() - 2; i >= 0; --i)
			{
				std::string_view tmp_name = gensym();
				Expr* ref1 = make_expr(expr->loc, ExprKind::VarRef);
				ref1->var_ref.name = tmp_name;
				Expr* ref2 = make_expr(expr->loc, ExprKind::VarRef);
				ref2->var_ref.name = tmp_name;

				Expr* if_e = make_expr(exprs[i]->loc, ExprKind::If);
				if_e->if_.test = ref1;
				if_e->if_.consequent = ref2;
				if_e->if_.alternate = result;

				Expr* let_e = make_expr(expr->loc, ExprKind::Let);
				let_e->let.names = arena.copy_slice({tmp_name});
				let_e->let.vals = arena.copy_slice({expand(exprs[i])});
				let_e->let.body = arena.copy_slice({if_e});
				result = let_e;
			}
			return result;
		}

		case ExprKind::Cond:
		{
			// (cond (test body) clause ...)
			//	 ==> (if test body (cond clause ...))
			// (cond (else body)) ==> body. (cond) is <void>, and so is falling off the
			// last clause with no else.
			Slice<Expr*>& clauses = expr->cond.clauses;
			if (clauses.empty())
			{
				return make_expr(expr->loc, ExprKind::UnknownLit);
			}
			Expr* result = nullptr;
			for (int i = clauses.size() - 2; i >= 0; i -= 2)
			{
				Expr* test = expand(clauses[i]);
				Expr* body = expand(clauses[i + 1]);
				if (test->kind == ExprKind::VarRef && test->var_ref.name == "else")
				{
					result = body;
					continue;
				}
				Expr* if_e = make_expr(test->loc, ExprKind::If);
				if_e->if_.test = test;
				if_e->if_.consequent = body;
				if_e->if_.alternate = result;
				result = if_e;
			}
			return result ? result : make_expr(expr->loc, ExprKind::UnknownLit);
		}

		case ExprKind::Call:
		case ExprKind::Apply:
		case ExprKind::SetBang:
		case ExprKind::SetRef:
		case ExprKind::IterNext:
		case ExprKind::If:
			walk_children(*this, expr, [&](Expr*& child) { child = expand(child); });
			return expr;

		case ExprKind::Lambda:
			walk_children(*this, expr, [&](Expr*& child) { child = expand(child); });
			expr->lambda.body = hoist_defines_in_body(expr->loc, expr->lambda.body);
			return expr;

		case ExprKind::Define:
			expr->define.value = expand(expr->define.value);
			return expr;
		default:
			return expr;
	}
}

Expr* Compiler::expand_let(Expr* expr)
{
	walk_children(*this, expr, [&](Expr*& child) { child = expand(child); });
	expr->let.body = hoist_defines_in_body(expr->loc, expr->let.body);
	return expr;
}

Expr* Compiler::expand_begin(Expr* expr)
{
	for (uint32_t i = 0; i < expr->begin.body.size(); ++i)
	{
		expr->begin.body[i] = expand(expr->begin.body[i]);
	}
	return expr;
}

// (define x e) ==> (set! x e), with x collected into names for the caller to bind
Expr* Compiler::rewrite_define_in(Expr* expr, OrderedNameSet& names)
{
	if (expr->kind == ExprKind::Define)
	{
		bool inserted = names.insert(expr->define.name);
		Expr* set_e = make_expr(expr->loc, ExprKind::SetBang);
		set_e->set_bang.name = expr->define.name;
		set_e->set_bang.value = expr->define.value;
		set_e->set_bang.is_init = inserted;
		return set_e;
	}
	// Begin is the only transparent sequence sugar sharing the enclosing scope,
	// so every other kind is treated as opaque.
	if (expr->kind == ExprKind::Begin)
	{
		for (uint32_t i = 0; i < expr->begin.body.size(); ++i)
		{
			expr->begin.body[i] = rewrite_define_in(expr->begin.body[i], names);
		}
	}
	return expr;
}

// form ... (define x e) form ...
//	 ==> (let ((x #f)) form ... (set! x e) form ...)
// One let binds every name defined in the body, and running each set! in place
// of its define gives the body letrec* semantics.
Slice<Expr*> Compiler::hoist_defines_in_body(SourceLoc loc, Slice<Expr*> body)
{
	OrderedNameSet names;
	for (uint32_t i = 0; i < body.size(); ++i)
	{
		body[i] = rewrite_define_in(body[i], names);
	}
	if (names.ordered.empty())
	{
		return body;
	}

	uint32_t count = static_cast<uint32_t>(names.ordered.size());

	Expr** vals = arena.alloc_array<Expr*>(count);
	for (uint32_t i = 0; i < count; ++i)
	{
		vals[i] = make_boolean_lit(loc, false);
	}

	Expr* let_e = make_expr(loc, ExprKind::Let);
	let_e->let.names = arena.copy_slice(names.ordered);
	let_e->let.vals = {vals, count};
	let_e->let.body = body;

	return arena.copy_slice({let_e});
}

Expr* Compiler::expand_letrec(Expr* expr)
{
	// (letrec ((x e) ...) body ...)
	//	 ==>
	// (let ((x #f) ...)
	//	 (set! x e) ...
	//	 body ...)
	// Sequential set!s give letrec* semantics, which is what almost all uses
	// of letrec actually want and matches what we accept for both keywords.
	uint32_t name_count = expr->let.names.size();

	Expr** sentinels = arena.alloc_array<Expr*>(name_count);
	for (uint32_t i = 0; i < name_count; ++i)
	{
		sentinels[i] = make_boolean_lit(expr->loc, false);
	}

	uint32_t body_count = name_count + expr->let.body.size();
	Expr** new_body = arena.alloc_array<Expr*>(body_count);
	for (uint32_t i = 0; i < name_count; ++i)
	{
		Expr* set_e = make_expr(expr->let.vals[i]->loc, ExprKind::SetBang);
		set_e->set_bang.name = expr->let.names[i];
		set_e->set_bang.value = expr->let.vals[i];
		set_e->set_bang.is_init = true;
		new_body[i] = set_e;
	}
	for (uint32_t i = 0; i < expr->let.body.size(); ++i)
	{
		new_body[name_count + i] = expr->let.body[i];
	}

	Expr* let_e = make_expr(expr->loc, ExprKind::Let);
	let_e->let.names = expr->let.names;
	let_e->let.vals = {sentinels, name_count};
	let_e->let.body = {new_body, body_count};

	return expand_let(let_e);
}

std::string_view Compiler::gensym()
{
	constexpr size_t max =
		sizeof("%t ") + std::numeric_limits<decltype(gensym_counter_)>::digits10 + 1;
	char* buf = static_cast<char*>(arena.alloc_raw(max, 1));
	// The embedded space cannot appear inside a lexed identifier, so a user
	// binding can never collide with a temp.
	char* end = std::format_to(buf, "%t {}", gensym_counter_++);
	*end = '\0';
	return {buf, static_cast<size_t>(end - buf)};
}

// ANF hoist temps are single-use by construction.
static bool is_anf_temp(std::string_view name)
{
	return name.starts_with("%t ");
}

Expr* Compiler::anf_wrap(AnfBindings& bindings, Expr* body)
{
	// bindings[0] becomes the outermost Let: vals evaluate in the order they
	// were collected.
	for (size_t i = bindings.size(); i-- > 0;)
	{
		Expr* let_e = make_expr(bindings[i].second->loc, ExprKind::Let);
		let_e->let.names = arena.copy_slice({bindings[i].first});
		let_e->let.vals = arena.copy_slice({bindings[i].second});
		let_e->let.body = arena.copy_slice({body});
		body = let_e;
	}
	return body;
}

Expr* Compiler::anf_atomize(Expr* expr, AnfBindings& bindings)
{
	switch (expr->kind)
	{
		case ExprKind::NumberLit:
		case ExprKind::StringLit:
		case ExprKind::BooleanLit:
		case ExprKind::CharacterLit:
		case ExprKind::SymbolLit:
		case ExprKind::UnknownLit:
		case ExprKind::VarRef:
		case ExprKind::PrimRef:
			return expr;

		case ExprKind::Lambda:
			return compute_anf(expr);

		default:
		{
			std::string_view tmp = gensym();
			bindings.push_back({tmp, compute_anf(expr)});
			Expr* ref = make_expr(expr->loc, ExprKind::VarRef);
			ref->var_ref.name = tmp;
			return ref;
		}
	}
}

Expr* Compiler::compute_anf(Expr* expr)
{
	switch (expr->kind)
	{
		case ExprKind::NumberLit:
		case ExprKind::StringLit:
		case ExprKind::BooleanLit:
		case ExprKind::CharacterLit:
		case ExprKind::SymbolLit:
		case ExprKind::UnknownLit:
		case ExprKind::VarRef:
		case ExprKind::PrimRef:
			return expr;

		case ExprKind::Lambda:
		case ExprKind::Let:
			walk_children(*this, expr, [&](Expr*& child) { child = compute_anf(child); });
			return expr;

		case ExprKind::If:
		{
			AnfBindings bindings;
			expr->if_.test = anf_atomize(expr->if_.test, bindings);
			expr->if_.consequent = compute_anf(expr->if_.consequent);
			if (expr->if_.alternate)
			{
				expr->if_.alternate = compute_anf(expr->if_.alternate);
			}
			return anf_wrap(bindings, expr);
		}

		case ExprKind::Begin:
		{
			// (begin e1 e2 e3) -> (let ((t1 e1)) (let ((t2 e2)) e3))
			Slice<Expr*>& body = expr->begin.body;
			if (body.empty())
			{
				return make_expr(expr->loc, ExprKind::UnknownLit);
			}
			AnfBindings bindings;
			for (uint32_t i = 0; i + 1 < body.size(); ++i)
			{
				bindings.push_back({gensym(), compute_anf(body[i])});
			}
			return anf_wrap(bindings, compute_anf(body.back()));
		}

		case ExprKind::Call:
		{
			Expr* proc = expr->call.proc;
			if (proc->kind == ExprKind::Lambda
					&& !proc->lambda.is_variadic
					&& proc->lambda.params.size() == expr->call.args.size())
			{
				// ((lambda (x ...) body ...) e ...) -> (let ((x e) ...) body ...)
				Expr* let_e = make_expr(expr->loc, ExprKind::Let);
				let_e->let.names = proc->lambda.params;
				let_e->let.vals = expr->call.args;
				let_e->let.body = proc->lambda.body;
				return compute_anf(let_e);
			}
			AnfBindings bindings;
			expr->call.proc = anf_atomize(proc, bindings);
			for (uint32_t i = 0; i < expr->call.args.size(); ++i)
			{
				expr->call.args[i] = anf_atomize(expr->call.args[i], bindings);
			}
			return anf_wrap(bindings, expr);
		}

		case ExprKind::Apply:
		{
			AnfBindings bindings;
			expr->apply.proc = anf_atomize(expr->apply.proc, bindings);
			expr->apply.args = anf_atomize(expr->apply.args, bindings);
			return anf_wrap(bindings, expr);
		}

		case ExprKind::SetBang:
		{
			AnfBindings bindings;
			expr->set_bang.value = anf_atomize(expr->set_bang.value, bindings);
			return anf_wrap(bindings, expr);
		}

		case ExprKind::SetRef:
		{
			AnfBindings bindings;
			expr->set_ref.obj = anf_atomize(expr->set_ref.obj, bindings);
			expr->set_ref.key = anf_atomize(expr->set_ref.key, bindings);
			expr->set_ref.value = anf_atomize(expr->set_ref.value, bindings);
			return anf_wrap(bindings, expr);
		}

		case ExprKind::IterNext:
		{
			AnfBindings bindings;
			expr->iter_next.cursor = anf_atomize(expr->iter_next.cursor, bindings);
			expr->iter_next.consequent = compute_anf(expr->iter_next.consequent);
			if (expr->iter_next.alternate)
			{
				expr->iter_next.alternate = compute_anf(expr->iter_next.alternate);
			}
			return anf_wrap(bindings, expr);
		}

		default:
			JETC_DIE(*this, expr->loc, "anf: unhandled ExprKind {} (surface form not expanded?)", expr->kind);
	}
}

void Compiler::verify_anf(Expr* expr)
{
	auto&& is_anf_atom = [](Expr* expr) -> bool
	{
		switch (expr->kind)
		{
			case ExprKind::NumberLit:
			case ExprKind::StringLit:
			case ExprKind::BooleanLit:
			case ExprKind::CharacterLit:
			case ExprKind::SymbolLit:
			case ExprKind::UnknownLit:
			case ExprKind::VarRef:
			case ExprKind::PrimRef:
			case ExprKind::Lambda:
				return true;
			default:
				return false;
		}
	};
	auto&& check_atom = [&](Expr* expr)
	{
		JETC_DIE_UNLESS(
			*this,
			expr->loc,
			is_anf_atom(expr),
			"anf: non-atomic operand (kind {})",
			expr->kind
			);
		verify_anf(expr);
	};

	switch (expr->kind)
	{
		case ExprKind::Call:
		case ExprKind::Apply:
		case ExprKind::SetBang:
		case ExprKind::SetRef:
			walk_children(*this, expr, check_atom);
			break;

		case ExprKind::If:
			check_atom(expr->if_.test);
			verify_anf(expr->if_.consequent);
			if (expr->if_.alternate)
			{
				verify_anf(expr->if_.alternate);
			}
			break;

		case ExprKind::IterNext:
			check_atom(expr->iter_next.cursor);
			verify_anf(expr->iter_next.consequent);
			if (expr->iter_next.alternate)
			{
				verify_anf(expr->iter_next.alternate);
			}
			break;

		default:
			walk_children(*this, expr, [&](Expr* child) { verify_anf(child); });
			break;
	}
}

bool Compiler::prim_binding_lowerable(Expr* ref, std::string_view prim)
{
	ResolvedBinding resolved{binding(ref)};
	if (resolved.lambda != toplevel_lambda_ || !definitely_assigned(ref))
	{
		return false;
	}
	LambdaBindings& tl = lambda_bindings_[toplevel_lambda_];
	if (get(tl.reassigned_after_init, resolved.breadth))
	{
		return false;
	}
	Expr* init = get(tl.bound_init, resolved.breadth);
	return init && init->kind == ExprKind::PrimRef && init->prim_ref.name == prim;
}

void Compiler::record_ref(ResolvedBinding binding)
{
	// Codegen wires each transit lambda's clo to forward the Slot, so
	// every lambda between owner and the current scope needs an upvalue entry.
	if (lambdas_.back() == binding.lambda)
	{
		return;
	}

	LambdaBindings& ob = lambda_bindings_[binding.lambda];
	set(ob.captured, binding.breadth, true);
	if (!get(ob.is_initialized, binding.breadth))
	{
		set(ob.captured_before_init, binding.breadth, true);
	}

	uint32_t bw = static_cast<uint32_t>(binding.breadth);
	uint64_t key = binding_key(binding);
	for (size_t i = lambdas_.size(); i-- > 0;)
	{
		Expr* lam = lambdas_[i];
		if (lam == binding.lambda)
		{
			return;
		}
		if (LambdaBindings& lb = lambda_bindings_[lam]; lb.upvalue_keys.insert(key).second)
		{
			lb.upvalues.push_back({binding.lambda, bw});
		}
	}
	JETC_DIE(*this, SourceLoc::none(), "record_ref: owner not in lambdas_");
}

void Compiler::record_set(ResolvedBinding binding, bool is_init, Expr* val)
{
	LambdaBindings& lb = lambda_bindings_[binding.lambda];
	if (!is_init || get(lb.is_initialized, binding.breadth))
	{
		set(lb.reassigned_after_init, binding.breadth, true);
		return;
	}
	set(lb.is_initialized, binding.breadth, true);
	if (val)
	{
		set(lb.bound_init, binding.breadth, val);
	}
}

std::optional<ResolvedBinding> Compiler::lookup_name(std::string_view name)
{
	for (size_t i = lambdas_.size(); i-- > 0;)
	{
		std::unordered_map<std::string_view, size_t>& idx = lambda_name_index_[i];
		if (auto it = idx.find(name); it != idx.end())
		{
			return ResolvedBinding{.lambda = lambdas_[i], .breadth = it->second};
		}
	}
	return std::nullopt;
}

void Compiler::push_lambda_scope(Expr* lambda, std::span<const std::string_view> names)
{
	lambdas_.push_back(lambda);
	lambda->lambda.slot_count = static_cast<uint32_t>(names.size());
	std::unordered_map<std::string_view, size_t> idx;
	idx.reserve(names.size());
	for (size_t b = 0; b < names.size(); ++b)
	{
		idx[names[b]] = b;
	}
	lambda_name_index_.push_back(std::move(idx));
}

void Compiler::pop_lambda_scope()
{
	lambdas_.pop_back();
	lambda_name_index_.pop_back();
}

void Compiler::freeze_lambda(Expr* lambda)
{
	LambdaBindings& lb = lambda_bindings_[lambda];

	lambda->lambda.upvalues = arena.copy_slice(lb.upvalues);

	uint32_t count = lambda->lambda.slot_count;
	bool* boxed = arena.alloc_array<bool>(count);
	bool* reassigned = arena.alloc_array<bool>(count);
	for (uint32_t slot = 0; slot < count; ++slot)
	{
		boxed[slot] = get(lb.captured, slot) && lb.needs_shared_storage(slot);
		reassigned[slot] = get(lb.reassigned_after_init, slot);
	}
	lambda->lambda.boxed_locals = {boxed, count};
	lambda->lambda.reassigned_after_init_locals = {reassigned, count};
}

void Compiler::compute_binding_addresses(Program& program)
{
	bindings_.assign(next_expr_id_ + 1, ResolvedBinding{});

	push_lambda_scope(toplevel_lambda_, toplevel_names_.ordered);
	for (Expr* form : program.forms)
	{
		compute_binding_addresses_in(form);
	}
	pop_lambda_scope();
}

void Compiler::recompute_lambda_bindings(Program& program)
{
	lambda_bindings_.clear();
	all_lambdas_.clear();

	lambdas_.push_back(toplevel_lambda_);
	for (Expr* form : program.forms)
	{
		recompute_lambda_bindings_in(form);
	}
	lambdas_.pop_back();
	all_lambdas_.push_back(toplevel_lambda_);
}

void Compiler::collect_binding_uses_in(Expr* expr)
{
	if (expr->kind == ExprKind::VarRef || expr->kind == ExprKind::SetBang)
	{
		if (ResolvedBinding binding = bindings_[expr->id]; binding.lambda)
		{
			++binding_use_counts_[binding_key(binding)];
		}
	}
	walk_children(*this, expr, [&](Expr* child) { collect_binding_uses_in(child); });
}

void Compiler::collect_binding_uses(Program& program)
{
	binding_use_counts_.clear();
	for (Expr* form : program.forms)
	{
		collect_binding_uses_in(form);
	}
}

uint32_t Compiler::binding_use_count(Expr* owner, uint32_t breadth)
{
	auto found = binding_use_counts_.find(binding_key({.lambda = owner, .breadth = breadth}));
	return found == binding_use_counts_.end() ? 0 : found->second;
}

bool Compiler::binding_used(Expr* owner, uint32_t breadth)
{
	return binding_use_count(owner, breadth) != 0;
}

namespace
{

	struct DefiniteAssignment
	{
		Compiler& db;
		std::unordered_set<uint64_t> defined{};
		std::vector<uint64_t> log{};
		std::vector<Expr*> pending{};

		void define(ResolvedBinding binding)
		{
			if (binding.lambda && defined.insert(binding_key(binding)).second)
			{
				log.push_back(binding_key(binding));
			}
		}

		void rollback(size_t mark)
		{
			for (size_t i = mark; i < log.size(); ++i)
			{
				defined.erase(log[i]);
			}
			log.resize(mark);
		}

		void flush()
		{
			std::vector<Expr*> ready{std::exchange(pending, {})};
			for (Expr* lambda : ready)
			{
				analyze_body(lambda->lambda.body);
			}
		}

		void analyze_body(Slice<Expr*> body)
		{
			size_t mark{log.size()};
			for (Expr* form : body)
			{
				walk(form);
			}
			flush();
			rollback(mark);
		}

		void walk_arms(Expr* consequent, Expr* alternate)
		{
			size_t mark{log.size()};
			walk(consequent);
			flush();
			rollback(mark);
			if (alternate)
			{
				walk(alternate);
				flush();
				rollback(mark);
			}
		}

		void walk(Expr* expr)
		{
			switch (expr->kind)
			{
				case ExprKind::NumberLit:
				case ExprKind::StringLit:
				case ExprKind::BooleanLit:
				case ExprKind::CharacterLit:
				case ExprKind::SymbolLit:
				case ExprKind::UnknownLit:
				case ExprKind::PrimRef:
					break;

				case ExprKind::VarRef:
					if (ResolvedBinding binding{get(db.bindings_, expr->id)};
							binding.lambda && defined.count(binding_key(binding)))
					{
						set(db.definitely_assigned_refs_, expr->id, true);
					}
					break;

				case ExprKind::Lambda:
					pending.push_back(expr);
					break;

				case ExprKind::Call:
				case ExprKind::Apply:
					walk_children(db, expr, [&](Expr* child)
					{
						walk(child);
					});
					flush();
					break;

				case ExprKind::SetBang:
					walk(expr->set_bang.value);
					if (expr->set_bang.is_init)
					{
						define(get(db.bindings_, expr->id));
					}
					break;

				case ExprKind::SetRef:
					walk_children(db, expr, [&](Expr* child)
					{
						walk(child);
					});
					break;

				case ExprKind::If:
					walk(expr->if_.test);
					flush();
					walk_arms(expr->if_.consequent, expr->if_.alternate);
					break;

				case ExprKind::IterNext:
					walk(expr->iter_next.cursor);
					flush();
					walk_arms(expr->iter_next.consequent, expr->iter_next.alternate);
					break;

				case ExprKind::Let:
				{
					for (Expr* val : expr->let.vals)
					{
						walk(val);
					}
					Compiler::LambdaBindings& owner_bindings{db.lambda_bindings_[expr->let.owner]};
					for (uint32_t i = 0; i < expr->let.names.size(); ++i)
					{
						size_t slot{expr->let.slot_base + i};
						if (!get(owner_bindings.is_initialized, slot) && !get(owner_bindings.reassigned_after_init, slot))
						{
							define({expr->let.owner, slot});
						}
					}
					for (Expr* form : expr->let.body)
					{
						walk(form);
					}
					break;
				}

				default:
					JETC_DIE(db, expr->loc, "definite-assignment: unhandled ExprKind {}", expr->kind);
			}
		}
	};

}

void Compiler::compute_definite_assignment(Program& program)
{
	definitely_assigned_refs_.assign(next_expr_id_ + 1, false);
	DefiniteAssignment pass{.db = *this};
	pass.analyze_body(program.forms);
}

bool Compiler::definitely_assigned(Expr* ref)
{
	return get(definitely_assigned_refs_, ref->id);
}

void Compiler::run_optimization_passes(Program& program)
{
	compute_definite_assignment(program);

	if (flags_.inlining)
	{
		run_anf_inline(program);
		recompute_lambda_bindings(program);
	}

	if (flags_.specialize_ops)
	{
		run_binarize(program);
	}

	collect_tail_calls(program);
	if (flags_.lift_lambdas)
	{
		run_lambda_lift(program);
		recompute_lambda_bindings(program);
	}
}

static uint32_t push_bound_names(
	Compiler& db,
	Slice<std::string_view>& names,
	std::vector<std::pair<std::string_view, std::optional<size_t>>>& shadowed)
{
	uint32_t& next_slot = db.lambdas_.back()->lambda.slot_count;
	std::unordered_map<std::string_view, size_t>& idx = db.lambda_name_index_.back();
	uint32_t slot_base = next_slot;
	for (std::string_view name : names)
	{
		size_t breadth = next_slot++;
		auto it = idx.find(name);
		shadowed.push_back({name,
			it == idx.end() ? std::nullopt : std::optional<size_t>(it->second)});
		idx[name] = breadth;
	}
	return slot_base;
}

static void pop_bound_names(
	Compiler& db,
	const std::vector<std::pair<std::string_view, std::optional<size_t>>>& shadowed)
{
	std::unordered_map<std::string_view, size_t>& idx = db.lambda_name_index_.back();
	for (auto it = shadowed.rbegin(); it != shadowed.rend(); ++it)
	{
		if (it->second)
		{
			idx[it->first] = *it->second;
		}
		else
		{
			idx.erase(it->first);
		}
	}
}

void Compiler::compute_binding_addresses_in(Expr* expr)
{
	switch (expr->kind)
	{
		case ExprKind::VarRef:
		{
			std::optional<ResolvedBinding> found = lookup_name(expr->var_ref.name);
			if (!found)
			{
				JETC_DIE(*this, expr->loc, "unresolved variable '{}'", expr->var_ref.name);
			}
			bindings_[expr->id] = *found;
			break;
		}

		case ExprKind::Lambda:
		{
			push_lambda_scope(expr, {expr->lambda.params.data, expr->lambda.params.size()});
			walk_children(*this, expr, [&](Expr* child) { compute_binding_addresses_in(child); });
			pop_lambda_scope();
			break;
		}

		case ExprKind::Let:
		{
			for (Expr* val : expr->let.vals)
			{
				compute_binding_addresses_in(val);
			}

			std::vector<std::pair<std::string_view, std::optional<size_t>>> shadowed;
			expr->let.owner = lambdas_.back();
			expr->let.slot_base = push_bound_names(*this, expr->let.names, shadowed);

			for (Expr* form : expr->let.body)
			{
				compute_binding_addresses_in(form);
			}

			pop_bound_names(*this, shadowed);
			break;
		}

		case ExprKind::IterNext:
		{
			compute_binding_addresses_in(expr->iter_next.cursor);
			std::vector<std::pair<std::string_view, std::optional<size_t>>> shadowed;
			expr->iter_next.owner = lambdas_.back();
			expr->iter_next.slot_base = push_bound_names(*this, expr->iter_next.names, shadowed);
			compute_binding_addresses_in(expr->iter_next.consequent);
			pop_bound_names(*this, shadowed);
			if (expr->iter_next.alternate)
			{
				compute_binding_addresses_in(expr->iter_next.alternate);
			}
			break;
		}

		case ExprKind::SetBang:
		{
			compute_binding_addresses_in(expr->set_bang.value);
			std::optional<ResolvedBinding> found = lookup_name(expr->set_bang.name);
			if (!found)
			{
				JETC_DIE(*this, expr->loc, "unresolved variable '{}' in set!", expr->set_bang.name);
			}
			bindings_[expr->id] = *found;
			break;
		}

		default:
			walk_children(*this, expr, [&](Expr* child)
			{
				compute_binding_addresses_in(child);
			});
			break;
	}
}

void Compiler::recompute_lambda_bindings_in(Expr* expr)
{
	switch (expr->kind)
	{
		case ExprKind::VarRef:
			if (!get(intrinsic_callee_, expr->id))
			{
				record_ref(bindings_[expr->id]);
			}
			break;

		case ExprKind::Lambda:
			lambdas_.push_back(expr);
			walk_children(*this, expr, [&](Expr* child)
			{
				recompute_lambda_bindings_in(child);
			});
			lambdas_.pop_back();
			all_lambdas_.push_back(expr);
			break;

		case ExprKind::SetBang:
		{
			recompute_lambda_bindings_in(expr->set_bang.value);
			ResolvedBinding binding = bindings_[expr->id];
			record_ref(binding);
			record_set(binding, expr->set_bang.is_init, expr->set_bang.value);
			break;
		}

		default:
			walk_children(*this, expr, [&](Expr* child)
			{
				recompute_lambda_bindings_in(child);
			});
			break;
	}
}

void Compiler::collect_tail_calls(Program& program)
{
	tail_cache_.assign(next_expr_id_ + 1, false);
	for (Expr* form : program.forms)
	{
		collect_tail_calls(form, false);
	}
}

void Compiler::collect_tail_calls(Expr* expr, bool in_tail)
{
	switch (expr->kind)
	{
		case ExprKind::Call:
			if (in_tail)
			{
				tail_cache_[expr->id] = true;
			}
			walk_children(*this, expr, [&](Expr* child)
			{
				collect_tail_calls(child, false);
			});
			break;

		case ExprKind::Lambda:
			for (uint32_t i = 0; i < expr->lambda.body.size(); ++i)
			{
				bool is_last = (i == expr->lambda.body.size() - 1);
				collect_tail_calls(expr->lambda.body[i], is_last);
			}
			break;

		case ExprKind::If:
			collect_tail_calls(expr->if_.test, false);
			collect_tail_calls(expr->if_.consequent, in_tail);
			if (expr->if_.alternate)
			{
				collect_tail_calls(expr->if_.alternate, in_tail);
			}
			break;

		case ExprKind::Let:
			for (Expr* val : expr->let.vals)
			{
				collect_tail_calls(val, false);
			}
			for (uint32_t i = 0; i < expr->let.body.size(); ++i)
			{
				bool is_last = (i == expr->let.body.size() - 1);
				collect_tail_calls(expr->let.body[i], is_last && in_tail);
			}
			break;

		case ExprKind::IterNext:
			collect_tail_calls(expr->iter_next.cursor, false);
			collect_tail_calls(expr->iter_next.consequent, in_tail);
			if (expr->iter_next.alternate)
			{
				collect_tail_calls(expr->iter_next.alternate, in_tail);
			}
			break;

		default:
			walk_children(*this, expr, [&](Expr* child)
			{
				collect_tail_calls(child, false);
			});
			break;
	}
}

namespace
{

	bool needs_slot(Expr* owner, uint32_t breadth)
	{
		return owner->lambda.boxed_locals[breadth];
	}

	std::optional<uint16_t> find_upvalue(Expr* current, Expr* owner, uint32_t breadth)
	{
		Slice<UpvalueRef>& ups = current->lambda.upvalues;
		for (uint32_t i = 0; i < ups.size(); ++i)
		{
			if (ups[i].owner == owner && ups[i].breadth == breadth)
			{
				return static_cast<uint16_t>(i);
			}
		}
		return std::nullopt;
	}

	bool is_literal_key(Expr* expr)
	{
		switch (expr->kind)
		{
			case ExprKind::NumberLit:
			case ExprKind::SymbolLit:
			case ExprKind::CharacterLit:
			case ExprKind::BooleanLit:
			case ExprKind::StringLit:
				return true;
			default:
				return false;
		}
	}

	template <typename T>
	T narrow_or_die(Compiler& db, SourceLoc loc, size_t val)
	{
		JETC_DIE_WHEN(
			db,
			loc,
			val > std::numeric_limits<T>::max(),
			"codegen: value {} overflows a narrower field",
			val
			);
		return static_cast<T>(val);
	}

	std::optional<Opcode> unary_arith_opcode(std::string_view name)
	{
		if (name == "truncate")
		{
			return Opcode::trunc;
		}
		if (name == "sqrt")
		{
			return Opcode::sqrt;
		}
		if (name == "floor")
		{
			return Opcode::floor;
		}
		if (name == "round")
		{
			return Opcode::round;
		}
		if (name == "ceiling")
		{
			return Opcode::ceil;
		}
		return std::nullopt;
	}

	std::optional<Opcode> binary_arith_opcode(std::string_view name)
	{
		if (name == "-")
		{
			return Opcode::sub;
		}
		if (name == "+")
		{
			return Opcode::add;
		}
		if (name == "*")
		{
			return Opcode::mul;
		}
		if (name == "/")
		{
			return Opcode::div;
		}
		if (name == "arithmetic-shift")
		{
			return Opcode::ash;
		}
		if (name == "bitwise-and")
		{
			return Opcode::band;
		}
		if (name == "min")
		{
			return Opcode::min;
		}
		if (name == "max")
		{
			return Opcode::max;
		}
		if (name == "=")
		{
			return Opcode::cmp;
		}
		if (name == "eq?")
		{
			return Opcode::eq;
		}
		if (name == "<")
		{
			return Opcode::lt;
		}
		if (name == "<=")
		{
			return Opcode::le;
		}
		if (name == ">")
		{
			return Opcode::gt;
		}
		if (name == ">=")
		{
			return Opcode::ge;
		}
		return std::nullopt;
	}

}

void Compiler::run_op_selection(Program& program)
{
	// Remove references to callees that will be lowered to intrinsics to avoid classifying them
	// as upvalues during instruction selection.
	intrinsic_callee_.assign(next_expr_id_ + 1, false);
	for (Expr* form : program.forms)
	{
		collect_intrinsic_callees(form, toplevel_lambda_);
	}
	recompute_lambda_bindings(program);
	collect_binding_uses(program);

	for (Expr* lambda : all_lambdas_)
	{
		freeze_lambda(lambda);
	}

	collect_branch_fusion_facts(program);
	selected_ops_.assign(next_expr_id_ + 1, std::nullopt);
	for (Expr* form : program.forms)
	{
		select_ops_in(form, toplevel_lambda_);
	}
	select_branch_fusions();
}

void Compiler::select_ops_in(Expr* expr, Expr* current)
{
	switch (expr->kind)
	{
		case ExprKind::VarRef:
			select_var_op(expr, current, false);
			break;

		case ExprKind::Call:
			if (get(intrinsic_callee_, expr->call.proc->id))
			{
				for (Expr* arg : expr->call.args)
				{
					select_ops_in(arg, current);
				}
			}
			else
			{
				walk_children(*this, expr, [&](Expr* child)
				{
					select_ops_in(child, current);
				});
			}
			select_call_op(expr, current);
			break;

		case ExprKind::Lambda:
			walk_children(*this, expr, [&](Expr* child)
			{
				select_ops_in(child, expr);
			});
			break;

		case ExprKind::SetBang:
			select_ops_in(expr->set_bang.value, current);
			select_var_op(expr, current, true);
			break;

		case ExprKind::SetRef:
			walk_children(*this, expr, [&](Expr* child)
			{
				select_ops_in(child, current);
			});
			select_field_op(expr, current, expr->set_ref.obj, expr->set_ref.key, Opcode::stk, Opcode::stki);
			break;

		case ExprKind::IterNext:
		{
			walk_children(*this, expr, [&](Expr* child)
			{
				select_ops_in(child, current);
			});
			OpSelection& sel = selected_ops_[expr->id].emplace();
			sel.op = expr->iter_next.names.size() == 1 ? Opcode::itn1 : Opcode::itn2;
			break;
		}

		default:
			walk_children(*this, expr, [&](Expr* child)
			{
				select_ops_in(child, current);
			});
			break;
	}
}

bool Compiler::is_self_tail_call(Expr* expr, Expr* current)
{
	if (expr->kind != ExprKind::Call)
	{
		return false;
	}
	Expr* proc = expr->call.proc;
	if (proc->kind != ExprKind::VarRef)
	{
		return false;
	}
	if (!is_tail(expr))
	{
		return false;
	}
	if (current->lambda.is_variadic)
	{
		return false;
	}
	if (current->lambda.params.size() != expr->call.args.size())
	{
		return false;
	}
	ResolvedBinding proc_binding = binding(proc);
	LambdaBindings& lb = lambda_bindings_[proc_binding.lambda];
	return !get(lb.reassigned_after_init, proc_binding.breadth)
				 && get(lb.bound_init, proc_binding.breadth) == current;
}

Compiler::PrimLowering Compiler::prim_call_lowering(Expr* call)
{
	if (!flags_.specialize_ops)
	{
		return {};
	}
	Expr* proc = call->call.proc;
	if (proc->kind == ExprKind::PrimRef)
	{
		if (proc->prim_ref.name == REF_HOLE_PRIM && call->call.args.size() == 2)
		{
			return {PrimLowering::Kind::Ref, Opcode::ldkm, Opcode::ldkmi};
		}
		if (proc->prim_ref.name == REF_DEFAULT_PRIM && call->call.args.size() == 3)
		{
			return {PrimLowering::Kind::Ref, Opcode::ldkd, Opcode::ldkdi};
		}
		return {};
	}
	if (proc->kind != ExprKind::VarRef)
	{
		return {};
	}
	std::string_view name = proc->var_ref.name;
	if (call->call.args.size() == 1)
	{
		if (name == "null?" && prim_binding_lowerable(proc, name))
		{
			return {PrimLowering::Kind::Unary, Opcode::eqi};
		}
		if (name == "car" && prim_binding_lowerable(proc, name))
		{
			return {PrimLowering::Kind::Unary, Opcode::car};
		}
		if (name == "cdr" && prim_binding_lowerable(proc, name))
		{
			return {PrimLowering::Kind::Unary, Opcode::cdr};
		}
		std::optional<Opcode> unary{unary_arith_opcode(name)};
		if (unary && prim_binding_lowerable(proc, name))
		{
			return {PrimLowering::Kind::Unary, *unary};
		}
	}
	if (call->call.args.size() != 2)
	{
		return {};
	}
	std::optional<Opcode> arith = binary_arith_opcode(name);
	if (!arith && name != "ref")
	{
		return {};
	}
	if (!prim_binding_lowerable(proc, name))
	{
		return {};
	}
	if (arith)
	{
		Expr* lhs{call->call.args[0]};
		Expr* rhs{call->call.args[1]};
		if (*arith == Opcode::mul
		    && lhs->kind == ExprKind::VarRef
		    && rhs->kind == ExprKind::VarRef
		    && binding(lhs) == binding(rhs))
		{
			return {PrimLowering::Kind::Unary, Opcode::sqr};
		}
		return {PrimLowering::Kind::Arith, *arith};
	}
	return {PrimLowering::Kind::Ref, Opcode::ldk, Opcode::ldki};
}

bool Compiler::is_intrinsic_callee(Expr* expr, Expr* current)
{
	if (!flags_.specialize_ops)
	{
		return false;
	}
	if (is_self_tail_call(expr, current))
	{
		return true;
	}
	return prim_call_lowering(expr).kind != PrimLowering::Kind::None;
}

void Compiler::collect_intrinsic_callees(Expr* expr, Expr* current)
{
	if (expr->kind == ExprKind::Call && is_intrinsic_callee(expr, current))
	{
		set(intrinsic_callee_, expr->call.proc->id, true);
	}
	if (expr->kind == ExprKind::Lambda)
	{
		current = expr;
	}
	walk_children(*this, expr, [&](Expr* child)
	{
		collect_intrinsic_callees(child, current);
	});
}

void Compiler::select_call_op(Expr* expr, Expr* current)
{
	Expr* proc = expr->call.proc;
	OpSelection& sel = selected_ops_[expr->id].emplace();
	sel.op = Opcode::c;

	if (proc->kind == ExprKind::PrimRef && proc->prim_ref.name == RESET_PRIM)
	{
		JETC_DIE_UNLESS(
			*this,
			expr->loc,
			expr->call.args.size() == 1,
			"{} expects exactly one argument",
			RESET_PRIM
			);
		sel.op = Opcode::rst;
		return;
	}

	if (proc->kind == ExprKind::PrimRef && proc->prim_ref.name == CORO_PRIM)
	{
		JETC_DIE_UNLESS(
			*this,
			expr->loc,
			expr->call.args.size() == 1,
			"{} expects exactly one argument",
			CORO_PRIM
			);
		sel.op = Opcode::coro;
		return;
	}

	if (!flags_.specialize_ops)
	{
		return;
	}

	if (is_self_tail_call(expr, current))
	{
		sel.op = Opcode::cst;
		return;
	}

	PrimLowering pl = prim_call_lowering(expr);
	if (pl.kind == PrimLowering::Kind::Unary)
	{
		sel.op = pl.op;
		return;
	}

	// Two-arg arithmetic: rr, or imm when the rhs is a number literal (or, for
	// eq, any literal key; non-immediates serialize as pool refs). Commutative
	// ops with a literal on the left swap operands to hit the immediate form.
	if (pl.kind == PrimLowering::Kind::Arith)
	{
		Opcode op = pl.op;
		auto&& is_imm_arg = [&](Expr* arg) -> bool
		{
			return arg->kind == ExprKind::NumberLit
					|| (op == Opcode::eq && is_literal_key(arg));
		};
		auto&& is_commutative = [](Opcode opcode) -> bool
		{
			return opcode == Opcode::add
					|| opcode == Opcode::mul
					|| opcode == Opcode::band
					|| opcode == Opcode::cmp
					|| opcode == Opcode::eq;
		};
		if (!is_imm_arg(expr->call.args[1]) && is_imm_arg(expr->call.args[0]) && is_commutative(op))
		{
			std::swap(expr->call.args[0], expr->call.args[1]);
		}
		if (is_imm_arg(expr->call.args[1]))
		{
			op = OPCODE_INFO[static_cast<size_t>(op)].i_variant;
		}
		sel.op = op;
		return;
	}

	if (pl.kind == PrimLowering::Kind::Ref)
	{
		select_field_op(expr, current, expr->call.args[0], expr->call.args[1], pl.op, pl.op_imm);
		return;
	}

	if (proc->kind != ExprKind::VarRef)
	{
		return;
	}

	ResolvedBinding proc_binding = binding(proc);

	// Callee whose init value is this very closure and is never reassigned: the
	// binding always holds the closure we're running, so call frame->closure
	// directly. Non-tail calls only: a tail self-call that cannot use the
	// self-tail loop (variadic or mismatched arity) has no direct tail opcode
	// and must lower through the normal call machinery instead.
	if (!is_tail(expr))
	{
		if (LambdaBindings& lb = lambda_bindings_[proc_binding.lambda];
				!get(lb.reassigned_after_init, proc_binding.breadth)
				&& get(lb.bound_init, proc_binding.breadth) == current)
		{
			sel.op = Opcode::cs0;
			return;
		}
	}

	bool slot = needs_slot(proc_binding.lambda, static_cast<uint32_t>(proc_binding.breadth));

	if (proc_binding.lambda != current && slot)
	{
		std::optional<uint16_t> found = find_upvalue(current, proc_binding.lambda,
																								 static_cast<uint32_t>(proc_binding.breadth));
		JETC_DIE_UNLESS(*this, expr->loc, found, "codegen: cacheable call missing upvalue entry");
		sel.op = Opcode::ccb0;
		sel.u.call_ic_slot.upvalue_idx = *found;
		return;
	}

	if (!slot)
	{
		if (proc_binding.lambda == current)
		{
			sel.op = Opcode::cl0;
			sel.u.call_ic_atom.idx = static_cast<uint16_t>(proc_binding.breadth);
		}
		else
		{
			std::optional<uint16_t> found = find_upvalue(current, proc_binding.lambda,
																									 static_cast<uint32_t>(proc_binding.breadth));
			JETC_DIE_UNLESS(*this, expr->loc, found, "codegen: cacheable call missing upvalue entry");
			sel.op = Opcode::cc0;
			sel.u.call_ic_atom.idx = *found;
		}
	}
}

bool Compiler::is_or_self_ref(Expr* if_expr)
{
	if (if_expr->kind != ExprKind::If
			|| if_expr->if_.test->kind != ExprKind::VarRef
			|| if_expr->if_.consequent->kind != ExprKind::VarRef)
	{
		return false;
	}
	ResolvedBinding test_binding = bindings_[if_expr->if_.test->id];
	ResolvedBinding cons_binding = bindings_[if_expr->if_.consequent->id];
	return test_binding.lambda != nullptr && test_binding == cons_binding;
}

void Compiler::collect_branch_fusion_facts(Program& program)
{
	branch_fusions_.clear();
	control_tests_.clear();
	control_test_bindings_.clear();

	std::unordered_set<uint32_t> control_ifs;

	auto&& mark_control_ifs = [&](Expr* expr, auto&& self) -> void
	{
		while (expr->kind == ExprKind::Let && !expr->let.body.empty())
		{
			expr = expr->let.body.back();
		}
		if (expr->kind == ExprKind::If)
		{
			control_ifs.insert(expr->id);
			self(expr->if_.consequent, self);
			if (expr->if_.alternate)
			{
				self(expr->if_.alternate, self);
			}
		}
	};

	auto&& collect_control_tests = [&](Expr* expr, auto&& self) -> void
	{
		if (expr->kind == ExprKind::Let
				&& !expr->let.names.empty()
				&& expr->let.body.size() == 1
				&& expr->let.body[0]->kind == ExprKind::If)
		{
			uint32_t last = expr->let.names.size() - 1;
			Expr* if_expr = expr->let.body[0];
			if (if_expr->if_.test->kind == ExprKind::VarRef)
			{
				ResolvedBinding binding{.lambda = expr->let.owner, .breadth = expr->let.slot_base + last};
				ResolvedBinding test_binding = bindings_[if_expr->if_.test->id];
				if (test_binding == binding && !needs_slot(binding.lambda, binding.breadth))
				{
					uint32_t uses = binding_use_count(binding.lambda, binding.breadth);
					bool single_control_use = (uses == 1)
							|| (uses == 2 && control_ifs.contains(if_expr->id) && is_or_self_ref(if_expr));
					if (single_control_use)
					{
						Expr* val = expr->let.vals[last];
						Expr* terminal = val;
						while (terminal->kind == ExprKind::Let && !terminal->let.body.empty())
						{
							terminal = terminal->let.body.back();
						}
						if (terminal->kind == ExprKind::If)
						{
							control_tests_[if_expr->id] = val;
							control_test_bindings_.insert(binding_key(binding));
							mark_control_ifs(val, mark_control_ifs);
						}
					}
				}
			}
		}
		walk_children(*this, expr, [&](Expr* child)
		{
			self(child, self);
		});
	};
	for (Expr* form : program.forms)
	{
		collect_control_tests(form, collect_control_tests);
	}

	struct Candidate
	{
		Expr* producer;
		Expr* branch = nullptr;
		uint32_t uses;
	};
	std::unordered_map<uint64_t, Candidate> candidates;
	auto&& collect_candidates = [&](Expr* expr, auto&& self) -> void
	{
		if (expr->kind == ExprKind::Let)
		{
			for (uint32_t i = 0; i < expr->let.names.size(); ++i)
			{
				if (!is_anf_temp(expr->let.names[i]))
				{
					continue;
				}
				Expr* value = expr->let.vals[i];
				while (value->kind == ExprKind::Let && value->let.body.size() == 1)
				{
					value = value->let.body[0];
				}
				if (value->kind == ExprKind::Call)
				{
					ResolvedBinding binding{.lambda = expr->let.owner, .breadth = expr->let.slot_base + i};
					if (needs_slot(binding.lambda, binding.breadth))
					{
						continue;
					}
					uint32_t uses = binding_use_count(binding.lambda, binding.breadth);
					candidates.emplace(binding_key(binding), Candidate{value, nullptr, uses});
				}
			}
		}
		walk_children(*this, expr, [&](Expr* child)
		{
			self(child, self);
		});
	};
	for (Expr* form : program.forms)
	{
		collect_candidates(form, collect_candidates);
	}
	auto&& candidate_for = [&](Expr* expr) -> Candidate*
	{
		ResolvedBinding binding = bindings_[expr->id];
		if (!binding.lambda)
		{
			return nullptr;
		}
		auto found = candidates.find(binding_key(binding));
		return found == candidates.end() ? nullptr : &found->second;
	};
	auto&& collect_branches = [&](Expr* expr, auto&& self) -> void
	{
		if (expr->kind == ExprKind::If && expr->if_.test->kind == ExprKind::VarRef)
		{
			if (Candidate* candidate = candidate_for(expr->if_.test); candidate)
			{
				candidate->branch = expr;
			}
		}
		walk_children(*this, expr, [&](Expr* child)
		{
			self(child, self);
		});
	};
	for (Expr* form : program.forms)
	{
		collect_branches(form, collect_branches);
	}
	for (const std::pair<const uint64_t, Candidate>& entry : candidates)
	{
		const Candidate& candidate = entry.second;
		if (!candidate.branch)
		{
			continue;
		}
		bool single_use = (candidate.uses == 1)
				|| (candidate.uses == 2
						&& control_ifs.contains(candidate.branch->id)
						&& is_or_self_ref(candidate.branch));
		if (single_use)
		{
			branch_fusions_[candidate.branch->id] = candidate.producer;
		}
	}
}

void Compiler::select_branch_fusions()
{
	for (auto it = branch_fusions_.begin(); it != branch_fusions_.end();)
	{
		Expr* comparison = it->second;
		Opcode op{selected_ops_[comparison->id]->op};
		std::optional<Opcode> fused{OPCODE_INFO[static_cast<size_t>(op)].branch_fusion};
		if (!fused)
		{
			it = branch_fusions_.erase(it);
			continue;
		}
		selected_ops_[comparison->id]->op = *fused;
		++it;
	}
}

void Compiler::select_field_op(
	Expr* expr,
	Expr* current,
	Expr* receiver,
	Expr* key,
	Opcode reg_op,
	Opcode imm_op)
{
	OpSelection& sel = selected_ops_[expr->id].emplace();

	if (!flags_.specialize_ops)
	{
		sel.op = reg_op;
		return;
	}

	sel.op = is_literal_key(key) ? imm_op : reg_op;
}

void Compiler::select_var_op(Expr* expr, Expr* current, bool is_set)
{
	ResolvedBinding binding_result = binding(expr);
	bool slot = needs_slot(binding_result.lambda, static_cast<uint32_t>(binding_result.breadth));
	OpSelection& sel = selected_ops_[expr->id].emplace();
	if (binding_result.lambda == current)
	{
		// mov marks a plain register access: refs read the register directly
		// (no code), sets write it.
		sel.op = slot ? (is_set ? Opcode::stb : Opcode::ldb) : Opcode::mov;
		sel.u.var.addr = narrow_or_die<uint16_t>(*this, expr->loc, binding_result.breadth);
		return;
	}
	std::optional<uint16_t> found =
		find_upvalue(current, binding_result.lambda, static_cast<uint32_t>(binding_result.breadth));
	std::string_view name = expr->kind == ExprKind::SetBang ? expr->set_bang.name : expr->var_ref.name;
	JETC_DIE_UNLESS(
		*this,
		expr->loc,
		found,
		"select-pass: ref to non-local without upvalue entry: '{}'",
		name
		);
	sel.op = is_set ? Opcode::stcb : (slot ? Opcode::ldcb : Opcode::ldc);
	sel.u.var.addr = *found;
}

namespace
{

	// Counts post-ANF nodes: every non-atomic operand costs an extra
	// Let + VarRef pair on top of the expression itself.
	constexpr uint32_t INLINE_BUDGET = 32;

	uint32_t count_exprs(Expr* expr);

	uint32_t count_exprs_slice(Slice<Expr*> body)
	{
		uint32_t count = 0;
		for (uint32_t i = 0; i < body.size(); ++i)
		{
			count += count_exprs(body[i]);
		}
		return count;
	}

	uint32_t count_exprs(Expr* expr)
	{
		if (!expr)
		{
			return 0;
		}
		uint32_t count = 1;
		switch (expr->kind)
		{
			case ExprKind::Call:
				count += count_exprs(expr->call.proc);
				count += count_exprs_slice(expr->call.args);
				break;
			case ExprKind::Apply:
				count += count_exprs(expr->apply.proc);
				count += count_exprs(expr->apply.args);
				break;
			case ExprKind::If:
				count += count_exprs(expr->if_.test);
				count += count_exprs(expr->if_.consequent);
				count += count_exprs(expr->if_.alternate);
				break;
			case ExprKind::Lambda:
				count += count_exprs_slice(expr->lambda.body);
				break;
			case ExprKind::SetBang:
				count += count_exprs(expr->set_bang.value);
				break;
			case ExprKind::SetRef:
				count += count_exprs(expr->set_ref.obj);
				count += count_exprs(expr->set_ref.key);
				count += count_exprs(expr->set_ref.value);
				break;
			case ExprKind::IterNext:
				count += count_exprs(expr->iter_next.cursor);
				count += count_exprs(expr->iter_next.consequent);
				count += count_exprs(expr->iter_next.alternate);
				break;
			case ExprKind::Let:
				count += count_exprs_slice(expr->let.vals);
				count += count_exprs_slice(expr->let.body);
				break;
			default:
				break;
		}
		return count;
	}

	struct AnfInline
	{
		Compiler& db;
		std::unordered_map<uint64_t, Expr*> lambda_cands{};
		std::unordered_map<uint64_t, Expr*> const_cands{};
		std::unordered_set<Expr*> candidate_lambdas{};
		// Candidates being spliced or walked at their own definition: calls
		// to them stay calls, so splicing terminates and a recursive body is
		// never unrolled into itself.
		std::unordered_set<Expr*> active{};
		std::vector<Expr*> hosts{};
		// Ids at or above this are clones this pass made. A cloned Let has no
		// row in the pre-pass analysis, so its locals' write flags are
		// unknowable and it never registers candidates.
		uint32_t first_clone_id;

		void consider(Expr* owner, size_t breadth, Expr* init)
		{
			if (init->kind == ExprKind::Lambda)
			{
				if (init->lambda.is_variadic || count_exprs_slice(init->lambda.body) > INLINE_BUDGET)
				{
					return;
				}
				lambda_cands[binding_key({owner, breadth})] = init;
				candidate_lambdas.insert(init);
			}
			else if (init->kind == ExprKind::NumberLit || init->kind == ExprKind::BooleanLit ||
							 init->kind == ExprKind::CharacterLit)
			{
				const_cands[binding_key({owner, breadth})] = init;
			}
		}

		struct CloneCtx
		{
			Expr* callee;
			Expr* host;
			uint32_t base;
			std::vector<std::pair<Expr*, Expr*>> lambda_stack;
		};

		ResolvedBinding translate(ResolvedBinding rb, CloneCtx& ctx)
		{
			if (rb.lambda == ctx.callee)
			{
				return {ctx.host, ctx.base + rb.breadth};
			}
			for (auto it = ctx.lambda_stack.rbegin(); it != ctx.lambda_stack.rend(); ++it)
			{
				if (it->first == rb.lambda)
				{
					rb.lambda = it->second;
					return rb;
				}
			}
			// A free variable of the whole spliced body: its scope encloses
			// the callee's definition and therefore every call site that can
			// reference the callee, so the binding is valid unchanged.
			return rb;
		}

		template <typename Declaration>
		void translate_declaration(const Declaration& source, Declaration& dest, SourceLoc loc, CloneCtx& ctx)
		{
			ResolvedBinding base = translate({source.owner, source.slot_base}, ctx);
			JETC_DIE_UNLESS(db, loc, base.lambda != source.owner, "anf-inline: declaration outside clone");
			dest.owner = base.lambda;
			dest.slot_base = static_cast<uint32_t>(base.breadth);
		}

		Slice<Expr*> clone_slice(Slice<Expr*> src, CloneCtx& ctx)
		{
			Expr** data = db.arena.alloc_array<Expr*>(src.size());
			for (uint32_t i = 0; i < src.size(); ++i)
			{
				data[i] = clone(src[i], ctx);
			}
			return {data, src.size()};
		}

		Expr* clone(Expr* orig, CloneCtx& ctx)
		{
			Expr* e = db.make_expr(orig->loc, orig->kind);
			switch (orig->kind)
			{
				case ExprKind::NumberLit:
					e->number_lit = orig->number_lit;
					break;
				case ExprKind::StringLit:
					e->string_lit = orig->string_lit;
					break;
				case ExprKind::BooleanLit:
					e->boolean_lit = orig->boolean_lit;
					break;
				case ExprKind::CharacterLit:
					e->character_lit = orig->character_lit;
					break;
				case ExprKind::SymbolLit:
					e->symbol_lit = orig->symbol_lit;
					break;
				case ExprKind::UnknownLit:
					e->unknown_lit = orig->unknown_lit;
					break;
				case ExprKind::PrimRef:
					e->prim_ref = orig->prim_ref;
					break;
				case ExprKind::VarRef:
					e->var_ref = orig->var_ref;
					set(db.bindings_, e->id, translate(get(db.bindings_, orig->id), ctx));
					set(db.definitely_assigned_refs_, e->id, db.definitely_assigned(orig));
					break;
				case ExprKind::Call:
					e->call.proc = clone(orig->call.proc, ctx);
					e->call.args = clone_slice(orig->call.args, ctx);
					break;
				case ExprKind::Apply:
					e->apply.proc = clone(orig->apply.proc, ctx);
					e->apply.args = clone(orig->apply.args, ctx);
					break;
				case ExprKind::Lambda:
					e->lambda.params = orig->lambda.params;
					e->lambda.is_variadic = orig->lambda.is_variadic;
					e->lambda.lambda_name = orig->lambda.lambda_name;
					e->lambda.slot_count = orig->lambda.slot_count;
					e->lambda.boxed_locals = {};
					e->lambda.reassigned_after_init_locals = {};
					e->lambda.upvalues = {};
					ctx.lambda_stack.push_back({orig, e});
					e->lambda.body = clone_slice(orig->lambda.body, ctx);
					ctx.lambda_stack.pop_back();
					break;
				case ExprKind::SetBang:
					e->set_bang.name = orig->set_bang.name;
					e->set_bang.is_init = orig->set_bang.is_init;
					e->set_bang.value = clone(orig->set_bang.value, ctx);
					set(db.bindings_, e->id, translate(get(db.bindings_, orig->id), ctx));
					break;
				case ExprKind::SetRef:
					e->set_ref.obj = clone(orig->set_ref.obj, ctx);
					e->set_ref.key = clone(orig->set_ref.key, ctx);
					e->set_ref.value = clone(orig->set_ref.value, ctx);
					break;
				case ExprKind::IterNext:
					e->iter_next.cursor = clone(orig->iter_next.cursor, ctx);
					e->iter_next.names = orig->iter_next.names;
					e->iter_next.consequent = clone(orig->iter_next.consequent, ctx);
					e->iter_next.alternate = orig->iter_next.alternate
																	 ? clone(orig->iter_next.alternate, ctx)
																	 : nullptr;
					translate_declaration(orig->iter_next, e->iter_next, orig->loc, ctx);
					break;
				case ExprKind::If:
					e->if_.test = clone(orig->if_.test, ctx);
					e->if_.consequent = clone(orig->if_.consequent, ctx);
					e->if_.alternate = orig->if_.alternate ? clone(orig->if_.alternate, ctx) : nullptr;
					break;
				case ExprKind::Let:
				{
					e->let.names = orig->let.names;
					translate_declaration(orig->let, e->let, orig->loc, ctx);
					e->let.vals = clone_slice(orig->let.vals, ctx);
					e->let.body = clone_slice(orig->let.body, ctx);
					break;
				}
				default:
					JETC_DIE(db, orig->loc, "anf-inline: unhandled ExprKind {} in clone", orig->kind);
			}
			return e;
		}

		Expr* splice(Expr* call, Expr* callee)
		{
			Expr* host = hosts.back();
			uint32_t base = host->lambda.slot_count;
			host->lambda.slot_count += callee->lambda.slot_count;

			CloneCtx ctx{callee, host, base, {}};
			Expr* e = db.make_expr(call->loc, ExprKind::Let);
			e->let.names = callee->lambda.params;
			e->let.vals = call->call.args;
			e->let.slot_base = base;
			e->let.owner = host;
			e->let.body = clone_slice(callee->lambda.body, ctx);
			return e;
		}

		Expr* walk(Expr* expr)
		{
			switch (expr->kind)
			{
				case ExprKind::NumberLit:
				case ExprKind::StringLit:
				case ExprKind::BooleanLit:
				case ExprKind::CharacterLit:
				case ExprKind::SymbolLit:
				case ExprKind::UnknownLit:
				case ExprKind::PrimRef:
					return expr;

				case ExprKind::VarRef:
				{
					auto it = const_cands.find(binding_key(get(db.bindings_, expr->id)));
					if (it == const_cands.end() || !db.definitely_assigned(expr))
					{
						return expr;
					}
					Expr* lit = it->second;
					Expr* e = db.make_expr(expr->loc, lit->kind);
					switch (lit->kind)
					{
						case ExprKind::NumberLit:
							e->number_lit = lit->number_lit;
							break;
						case ExprKind::BooleanLit:
							e->boolean_lit = lit->boolean_lit;
							break;
						case ExprKind::CharacterLit:
							e->character_lit = lit->character_lit;
							break;
						default:
							JETC_DIE(db, expr->loc, "anf-inline: non-literal const candidate");
					}
					return e;
				}

				case ExprKind::Call:
				{
					Expr* proc = expr->call.proc;
					if (proc->kind == ExprKind::VarRef && db.definitely_assigned(proc))
					{
						if (auto it = lambda_cands.find(binding_key(get(db.bindings_, proc->id)));
								it != lambda_cands.end())
						{
							if (Expr* callee = it->second;
									callee->lambda.params.size() == expr->call.args.size() && !active.count(
									callee))
							{
								Expr* let = splice(expr, callee);
								active.insert(callee);
								let = walk(let);
								active.erase(callee);
								return let;
							}
						}
					}
					walk_children(db, expr, [&](Expr*& child)
					{
						child = walk(child);
					});
					return expr;
				}

				case ExprKind::Apply:
				case ExprKind::SetBang:
				case ExprKind::SetRef:
				case ExprKind::IterNext:
				case ExprKind::If:
					walk_children(db, expr, [&](Expr*& child)
					{
						child = walk(child);
					});
					return expr;

				case ExprKind::Lambda:
				{
					bool guard = candidate_lambdas.count(expr) && active.insert(expr).second;
					hosts.push_back(expr);
					walk_children(db, expr, [&](Expr*& child)
					{
						child = walk(child);
					});
					hosts.pop_back();
					if (guard)
					{
						active.erase(expr);
					}
					return expr;
				}

				case ExprKind::Let:
				{
					if (expr->id < first_clone_id)
					{
						Compiler::LambdaBindings& ob = db.lambda_bindings_[expr->let.owner];
						for (uint32_t i = 0; i < expr->let.names.size(); ++i)
						{
							// A never-written slot's val is its value for the
							// whole scope; a written one (incl. letrec-style
							// is_init set!s over #f sentinels) is covered by
							// bound_init candidacy instead.
							if (!get(ob.is_initialized, expr->let.slot_base + i)
									&& !get(ob.reassigned_after_init, expr->let.slot_base + i))
							{
								consider(expr->let.owner, expr->let.slot_base + i, expr->let.vals[i]);
							}
						}
					}
					walk_children(db, expr, [&](Expr*& child)
					{
						child = walk(child);
					});
					return expr;
				}

				default:
					JETC_DIE(db, expr->loc, "anf-inline: unhandled ExprKind {}", expr->kind);
			}
		}
	};

}

void Compiler::run_anf_inline(Program& program)
{
	// Needs current recompute_lambda_bindings results, and the caller must rerun
	// that pass afterwards: splices change captures and upvalues.
	AnfInline pass{.db = *this, .first_clone_id = next_expr_id_};
	pass.hosts.push_back(toplevel_lambda_);

	for (Expr* L : all_lambdas_)
	{
		LambdaBindings& lb = lambda_bindings_[L];
		for (size_t i = 0; i < lb.bound_init.size(); ++i)
		{
			if (Expr* init = lb.bound_init[i]; init && !get(lb.reassigned_after_init, i))
			{
				pass.consider(L, i, init);
			}
		}
	}

	for (uint32_t i = 0; i < program.forms.size(); ++i)
	{
		program.forms[i] = pass.walk(program.forms[i]);
		verify_anf(program.forms[i]);
	}
}

namespace
{

	bool is_binarizable(std::string_view name)
	{
		// + - * / must stay a subset of select_call_op's fused names: a binarized
		// chain the selection cannot fuse is strictly worse than one n-ary call.
		// ref folds a key path into single-step field loads.
		return name == "+" || name == "-" || name == "*" || name == "/" || name == "ref";
	}

	struct Binarize
	{
		Compiler& db;

		bool lowerable(Expr* e)
		{
			if (e->call.args.size() < 3 || e->call.proc->kind != ExprKind::VarRef)
			{
				return false;
			}
			std::string_view name = e->call.proc->var_ref.name;
			return is_binarizable(name) && db.prim_binding_lowerable(e->call.proc, name);
		}

		Expr* make_binary(SourceLoc loc, Expr* proc, Expr* lhs, Expr* rhs)
		{
			Expr* e = db.make_expr(loc, ExprKind::Call);
			e->call.proc = proc;
			e->call.args = db.arena.copy_slice({lhs, rhs});
			return e;
		}

		Expr* clone_proc(Expr* proc)
		{
			ResolvedBinding source{get(db.bindings_, proc->id)};

			Expr* e = db.make_expr(proc->loc, ExprKind::VarRef);
			e->var_ref.name = proc->var_ref.name;
			set(db.bindings_, e->id, source);
			set(db.definitely_assigned_refs_, e->id, db.definitely_assigned(proc));
			return e;
		}

		void walk(Expr* expr)
		{
			walk_children(db, expr, [&](Expr* child)
			{
				walk(child);
			});
			if (expr->kind != ExprKind::Call || !lowerable(expr))
			{
				return;
			}
			// (op a b c) -> (op (op a b) c), left-nested like the prim's fold:
			// bit-identical for arithmetic doubles, a left-to-right path for ref.
			Slice<Expr*> args = expr->call.args;
			Expr* acc = args[0];
			for (uint32_t i = 1; i + 1 < args.size(); ++i)
			{
				acc = make_binary(expr->loc, clone_proc(expr->call.proc), acc, args[i]);
			}
			expr->call.args = db.arena.copy_slice({acc, args.back()});
		}
	};

}

void Compiler::run_binarize(Program& program)
{
	Binarize pass{.db = *this};
	for (Expr* form : program.forms)
	{
		pass.walk(form);
	}
}

namespace
{

	struct LambdaLift
	{
		struct Capture
		{
			ResolvedBinding binding;
			std::string_view name;
		};
		using Parameters = std::unordered_map<uint64_t, uint32_t>;

		Compiler& db;
		ResolvedBinding self;
		Expr* lambda;
		std::vector<Expr*> calls{};
		std::vector<Capture> captures{};
		Parameters parameters{};

		template <typename Visit>
		void walk_values(Expr* expr, Visit&& visit)
		{
			// A primitive may also be passed as a value. Keep its intrinsic calls direct.
			if (expr->kind == ExprKind::Call
					&& db.prim_call_lowering(expr).kind != Compiler::PrimLowering::Kind::None)
			{
				for (Expr* arg : expr->call.args)
				{
					visit(arg);
				}
				return;
			}
			walk_children(db, expr, visit);
		}

		bool analyze(Expr* expr, uint32_t depth, Expr* call = nullptr)
		{
			// Depth zero is outside the initializer. Descendants can call self,
			// but only direct reads in the initializer select new parameters.
			if (expr == lambda || (depth && expr->kind == ExprKind::Lambda))
			{
				++depth;
			}
			if (expr->kind == ExprKind::VarRef)
			{
				ResolvedBinding source = db.binding(expr);
				if (source == self)
				{
					if (!call || call->call.args.size() != lambda->lambda.params.size() || (depth && !db.is_tail(call)))
					{
						return false;
					}
					calls.push_back(call);
				}
				else if (depth == 1 && source.lambda != lambda
								 && !db.lambda_bindings_[source.lambda].needs_shared_storage(source.breadth)
								 && parameters.try_emplace(binding_key(source), captures.size()).second)
				{
					captures.push_back({source, expr->var_ref.name});
				}
				return true;
			}

			bool eligible = true;
			walk_values(expr, [&](Expr* child)
			{
				bool callee = expr->kind == ExprKind::Call && child == expr->call.proc;
				eligible = eligible && analyze(child, depth, callee ? expr : nullptr);
			});
			return eligible;
		}

		void translate(Expr* expr, uint32_t count)
		{
			if (expr->kind == ExprKind::VarRef || expr->kind == ExprKind::SetBang)
			{
				ResolvedBinding& source = db.bindings_[expr->id];
				if (source.lambda == lambda)
				{
					source.breadth += count;
				}
				else if (Parameters::const_iterator found = parameters.find(binding_key(source));
								 found != parameters.end())
				{
					source = {lambda, found->second};
				}
			}
			else if (expr->kind == ExprKind::Let && expr->let.owner == lambda)
			{
				expr->let.slot_base += count;
			}
			else if (expr->kind == ExprKind::IterNext && expr->iter_next.owner == lambda)
			{
				expr->iter_next.slot_base += count;
			}

			walk_values(expr, [&](Expr* child) { translate(child, count); });
		}

		void rewrite()
		{
			uint32_t count = static_cast<uint32_t>(captures.size());
			Slice<std::string_view>& params = lambda->lambda.params;
			std::string_view* names = db.arena.alloc_array<std::string_view>(count + params.size());
			for (uint32_t index = 0; index < count; ++index)
			{
				names[index] = captures[index].name;
			}
			std::copy(params.begin(), params.end(), names + count);
			params = {names, count + params.size()};
			lambda->lambda.slot_count += count;

			// Start every call in the original coordinates. The body translation
			// below also maps recursive arguments to the new parameter prefix.
			for (Expr* call : calls)
			{
				Slice<Expr*>& args = call->call.args;
				Expr** values = db.arena.alloc_array<Expr*>(count + args.size());
				for (uint32_t index = 0; index < count; ++index)
				{
					Expr* ref = db.make_expr(call->loc, ExprKind::VarRef);
					ref->var_ref.name = captures[index].name;
					set(db.bindings_, ref->id, captures[index].binding);
					values[index] = ref;
				}
				std::copy(args.begin(), args.end(), values + count);
				args = {values, count + args.size()};
			}

			translate(lambda, count);
		}
	};

	void lift_lambdas(Compiler& db, Expr* expr)
	{
		walk_children(db, expr, [&](Expr* child) { lift_lambdas(db, child); });
		if (expr->kind != ExprKind::Let || expr->let.names.size() != 1)
		{
			return;
		}

		ResolvedBinding self{expr->let.owner, expr->let.slot_base};
		Compiler::LambdaBindings& owner = db.lambda_bindings_[self.lambda];
		Expr* lambda = get(owner.bound_init, self.breadth);
		if (!lambda || lambda->kind != ExprKind::Lambda || lambda->lambda.is_variadic
				|| get(owner.reassigned_after_init, self.breadth))
		{
			return;
		}

		LambdaLift lift{db, self, lambda};
		for (Expr* form : expr->let.body)
		{
			if (!lift.analyze(form, 0))
			{
				return;
			}
		}
		if (!lift.captures.empty() && !lift.calls.empty())
		{
			lift.rewrite();
		}
	}

}

void Compiler::run_lambda_lift(Program& program)
{
	for (Expr* form : program.forms)
	{
		lift_lambdas(*this, form);
	}
}

namespace
{

	struct LirInst
	{
		Opcode op;
		UnboxedFloatMode unboxed_float_mode{UnboxedFloatMode::Start};
		union
		{
			struct { uint16_t dst; uint16_t src; } mov;
			struct { uint16_t dst0; uint16_t src0; uint16_t dst1; uint16_t src1; } mov2;
			struct { uint16_t dst; uint16_t idx; } load;
			struct { uint16_t idx; uint16_t src; } store;
			struct { uint16_t dst; uint64_t imm; } ldi;
			struct { uint16_t reg; } box;
			struct { uint16_t src; } ret;
			struct { uint32_t id; uint16_t src; } label;
			struct
			{
				uint32_t id;
				uint16_t lhs;
				uint16_t rhs;
			} if_cmp;
			struct
			{
				uint32_t id;
				uint16_t lhs;
				uint64_t imm;
			} if_cmp_imm;
			struct { uint16_t width; uint16_t nargs; uint16_t callee; uint16_t upvalue_idx; uint16_t idx; } call;
			struct { uint16_t dst; uint16_t pool_idx; uint16_t first_capture; uint16_t n_captures; } closure;
			struct { uint16_t dst; uint16_t lhs; uint16_t rhs; } arith;
			struct { uint16_t dst; uint16_t lhs; uint64_t imm; } arith_imm;
			struct { uint16_t dst; uint16_t obj; uint16_t key; uint16_t val; } field;
			struct { uint16_t dst; uint16_t obj; uint64_t key; uint16_t val; } field_imm;
			struct { uint32_t id; uint16_t cursor; uint16_t dst0; uint16_t dst1; } iter;
		} u;
		// Stamped from the SourceLoc passed to LirEmitter::emit; line 0 means
		// no position.
		SourceLoc loc;
	};

	// Unboxed-float chain state: describes code[inst_idx] when a following
	// arithmetic op may fuse it into a float chain. expr is the defining
	// expression; binding, when present, is a single-use, non-reassigned
	// local whose home register equals dst. Survives pure straight-line
	// loads that neither read nor write dst; any other emit clears it.
	struct UnboxedFloatProducer
	{
		Expr* expr{nullptr};
		std::optional<uint64_t> binding;
		uint16_t dst{};
		size_t inst_idx{};
		explicit operator bool() const { return expr != nullptr; }
	};

	struct LirLambda
	{
		std::vector<LirInst> code;
		// make_closure payload, never code: closure insts hold (first, n)
		// into this sidecar.
		std::vector<OP_make_closure_capture> captures;
		bool is_variadic = false;
		uint32_t n_params = 0;
		// Registers [0, reg_floor) are params (identity, call convention).
		// Above the floor, allocation is first-fit over reg_used; reg_used[i]
		// is register reg_floor + i; the frame high water is reg_floor + reg_used.size().
		size_t reg_floor = 0;
		std::vector<bool> reg_used;
		SourceLoc loc;

		size_t frame_regs() const
		{
			return reg_floor + reg_used.size();
		}
		uint16_t pool_slot = 0;		// unused for the toplevel (index 0)
		std::string_view lambda_name;
		// Physical register per binding breadth; absent means the identity
		// register (call results adopted as homes).
		std::unordered_map<uint16_t, uint16_t> phys_home;
		std::unordered_set<uint16_t> temp_regs;
		UnboxedFloatProducer producer;
	};

	struct LirProgram
	{
		std::vector<LirLambda> lambdas;		 // [0] = toplevel
		std::vector<std::string> pool;		 // lambda entries stay empty until emit
		std::vector<int32_t> pool_to_lambda;	// pool slot -> lambdas index, -1 = constant
		uint32_t next_label = 0;
	};

	struct LirEmitter
	{
		Compiler& db;
		LirProgram& prog;
		std::vector<Expr*> outer_lambdas{db.toplevel_lambda_};
		std::vector<uint32_t> lambda_stack{0};

		// Lambda entries bypass the dedup: one pool slot per Lambda expr.
		std::unordered_map<std::string, uint16_t> pool_idx{};

		// Windows allocated ahead of their call site by argument sinking, keyed by
		// the Call expr id.
		std::unordered_map<uint32_t, uint16_t> call_windows{};
		struct SelfTailSave
		{
			uint16_t target;
			uint16_t temp;
		};
		std::unordered_map<uint32_t, SelfTailSave> self_tail_saves{};

		LirLambda& current_lambda()
		{
			// prog.lambdas reallocates as nested lambdas append; never hold the
			// returned reference across a recursive walk.
			return prog.lambdas[lambda_stack.back()];
		}

		static LirInst inst(Opcode op)
		{
			LirInst i{};
			i.op = op;
			return i;
		}

		static bool preserves_unboxed_float(const LirInst& instruction, uint16_t producer_dst)
		{
			switch (instruction.op)
			{
				case Opcode::ldi:
					return instruction.u.ldi.dst != producer_dst;
				case Opcode::ldc:
				case Opcode::ldcb:
					return instruction.u.load.dst != producer_dst;
				case Opcode::ldb:
					return instruction.u.load.dst != producer_dst
						&& instruction.u.load.idx != producer_dst;
				case Opcode::mov:
					return instruction.u.mov.dst != producer_dst
						&& instruction.u.mov.src != producer_dst;
				default:
					return false;
			}
		}

		void emit(SourceLoc loc, LirInst i)
		{
			i.loc = loc;
			LirLambda& lambda{current_lambda()};
			if (lambda.producer && !preserves_unboxed_float(i, lambda.producer.dst))
			{
				lambda.producer = {};
			}
			lambda.code.push_back(i);
		}

		void unboxed_float_rewrite(SourceLoc loc, LirInst& instruction, Opcode opcode, UnboxedFloatMode mode)
		{
			JETC_DIE_UNLESS(db, loc, unboxed_float_valid(opcode, mode),
										 "codegen: invalid unboxed float instruction");
			instruction.op = opcode;
			instruction.unboxed_float_mode = mode;
		}

		static std::optional<Opcode> unboxed_float_opcode(Opcode opcode)
		{
			size_t idx{static_cast<size_t>(opcode)};
			JET_DIE_UNLESS(nullptr, idx < OPCODE_COUNT, "unknown opcode {}", idx);
			return OPCODE_INFO[idx].unboxed_float_opcode;
		}

		void unboxed_float_mark_binding(Expr* owner, uint16_t breadth, uint16_t home)
		{
			if (db.binding_use_count(owner, breadth) != 1 || owner->lambda.reassigned_after_init_locals[breadth])
			{
				return;
			}
			LirLambda& lambda{current_lambda()};
			if (lambda.producer
					&& lambda.producer.inst_idx + 1 == lambda.code.size()
					&& lambda.producer.dst == home)
			{
				lambda.producer.binding = binding_key({.lambda = owner, .breadth = breadth});
			}
		}

		void unboxed_float_strip_store(LirInst& previous)
		{
			UnboxedFloatMode mode;
			switch (previous.unboxed_float_mode)
			{
				case UnboxedFloatMode::StoreLeft:
					mode = UnboxedFloatMode::Left;
					break;
				case UnboxedFloatMode::StoreRight:
					mode = UnboxedFloatMode::Right;
					break;
				case UnboxedFloatMode::StoreImm:
					mode = UnboxedFloatMode::Imm;
					break;
				default:
					mode = is_iform(previous.op) ? UnboxedFloatMode::StartImm : UnboxedFloatMode::Start;
			}
			unboxed_float_rewrite(previous.loc, previous, *unboxed_float_opcode(previous.op), mode);
		}

		void emit_arithmetic(Expr* expression, LirInst inst)
		{
			LirLambda& lambda{current_lambda()};
			std::optional<Opcode> opcode{unboxed_float_opcode(inst.op)};
			if (opcode && lambda.producer)
			{
				LirInst& previous{lambda.code[lambda.producer.inst_idx]};
				auto&& matches = [&](size_t arg)
				{
					Expr* argument{expression->call.args[arg]};
					return argument == lambda.producer.expr
								 || (lambda.producer.binding && argument->kind == ExprKind::VarRef
										 && binding_key(db.binding(argument)) == *lambda.producer.binding);
				};
				bool imm{is_iform(inst.op)};
				bool lhs{matches(0) && inst.u.arith.lhs == lambda.producer.dst};
				bool rhs{expression->call.args.size() == 2 && !imm && matches(1)
								 && inst.u.arith.rhs == lambda.producer.dst};
				if (lhs || rhs)
				{
					// Previous has not been consumed yet, so it is either boxed or a
					// Store* tail of an active chain.
					unboxed_float_strip_store(previous);
					unboxed_float_rewrite(
						expression->loc,
						inst,
						*opcode,
						imm
						? UnboxedFloatMode::StoreImm
						: lhs
							? UnboxedFloatMode::StoreLeft
							: UnboxedFloatMode::StoreRight);
				}
			}
			emit(expression->loc, inst);
			if (opcode && unboxed_float_kind(*opcode) != UnboxedFloatKind::Comparison)
			{
				lambda.producer = {
					.expr = expression,
					.binding = std::nullopt,
					.dst = inst.u.arith.dst,
					.inst_idx = lambda.code.size() - 1};
			}
		}

		uint16_t alloc_reg(SourceLoc loc)
		{
			LirLambda& L = current_lambda();
			std::vector<bool>& used = L.reg_used;
			for (size_t i = 0; i < used.size(); ++i)
			{
				if (!used[i])
				{
					used[i] = true;
					return narrow_or_die<uint16_t>(db, loc, L.reg_floor + i);
				}
			}
			used.push_back(true);
			constexpr size_t reg_limit = std::numeric_limits<uint16_t>::max();
			JETC_DIE_WHEN(db, loc, L.frame_regs() > reg_limit, "codegen: frame exceeds {} registers",
										reg_limit);
			return narrow_or_die<uint16_t>(db, loc, L.reg_floor + used.size() - 1);
		}

		uint16_t alloc_window(SourceLoc loc, size_t n)
		{
			// A call window sits above every live register: the VM overlays the
			// callee's frame on the window (op_enter_lambda_fast: base = args -
			// stack_base), so the call clobbers everything above the window's
			// first slot. Registers above a pending window may still be handed
			// out: whatever lands there is consumed before the pending call is
			// emitted (ANF hoists each call's operand temps immediately before
			// its own binding; verify_anf guards it).
			if (n == 0)
			{
				n = 1;
			}
			LirLambda& L = current_lambda();
			std::vector<bool>& used = L.reg_used;
			size_t top = 0;
			for (size_t i = used.size(); i-- > 0;)
			{
				if (used[i])
				{
					top = i + 1;
					break;
				}
			}
			if (used.size() < top + n)
			{
				used.resize(top + n);
			}
			for (size_t i = top; i < top + n; ++i)
			{
				used[i] = true;
			}
			constexpr size_t reg_limit = std::numeric_limits<uint16_t>::max();
			JETC_DIE_WHEN(db, loc, L.frame_regs() > reg_limit, "codegen: frame exceeds {} registers",
										reg_limit);
			return narrow_or_die<uint16_t>(db, loc, L.reg_floor + top);
		}

		void release_reg(uint16_t reg)
		{
			LirLambda& L = current_lambda();
			size_t slot = reg - L.reg_floor;
			JETC_DIE_WHEN(db, L.loc, slot >= L.reg_used.size(), "codegen: release of unallocated register {}",
										reg);
			JETC_DIE_WHEN(db, L.loc, !L.reg_used[slot], "codegen: double release of register {}", reg);
			L.reg_used[slot] = false;
		}

		void mark_temp(uint16_t reg) { current_lambda().temp_regs.insert(reg); }

		void release_if_temp(uint16_t reg)
		{
			if (current_lambda().temp_regs.erase(reg) != 0)
			{
				release_reg(reg);
			}
		}

		uint16_t physical(uint16_t breadth)
		{
			std::unordered_map<uint16_t, uint16_t>& m = current_lambda().phys_home;
			auto it = m.find(breadth);
			return it == m.end() ? breadth : it->second;
		}

		// Find-or-allocate the window for a call site; argument sinking claims it
		// ahead of emit_call reaching the site.
		uint16_t claim_call_window(Expr* call_expr, size_t nargs)
		{
			auto it = call_windows.find(call_expr->id);
			if (it == call_windows.end())
			{
				it = call_windows.emplace(call_expr->id, alloc_window(call_expr->loc, nargs)).first;
			}
			return it->second;
		}

		void emit_mov(SourceLoc loc, uint16_t dst, uint16_t src)
		{
			if (dst == src)
			{
				return;
			}
			LirInst i = inst(Opcode::mov);
			i.u.mov.dst = dst;
			i.u.mov.src = src;
			emit(loc, i);
		}

		void emit_load(SourceLoc loc, Opcode op, uint16_t dst, uint16_t idx)
		{
			LirInst i = inst(op);
			i.u.load.dst = dst;
			i.u.load.idx = idx;
			emit(loc, i);
		}

		void emit_store(SourceLoc loc, Opcode op, uint16_t idx, uint16_t src)
		{
			LirInst i = inst(op);
			i.u.store.idx = idx;
			i.u.store.src = src;
			emit(loc, i);
		}

		void emit_box(SourceLoc loc, uint16_t reg)
		{
			LirInst i = inst(Opcode::box);
			i.u.box.reg = reg;
			emit(loc, i);
		}

		void emit_label(SourceLoc loc, Opcode op, uint32_t id, uint16_t src = 0)
		{
			LirInst i = inst(op);
			i.u.label.id = id;
			i.u.label.src = src;
			emit(loc, i);
		}

		void emit_ldi_pool(SourceLoc loc, uint16_t dst, uint16_t idx)
		{
			emit_ldi(loc, dst, pool_ref_bits(idx));
		}

		void emit_ldi(SourceLoc loc, uint16_t dst, uint64_t imm)
		{
			LirInst i = inst(Opcode::ldi);
			i.u.ldi.dst = dst;
			i.u.ldi.imm = imm;
			emit(loc, i);
		}

		// Serialized immediate operand for a literal: immediate atoms bake their
		// bits; symbols and strings serialize as pool refs.
		uint64_t literal_imm(Expr* expr)
		{
			switch (expr->kind)
			{
				case ExprKind::NumberLit:
					return box(Number::from_ieee(number_lit_value(expr->number_lit.text))).bits;
				case ExprKind::BooleanLit:
					return box(expr->boolean_lit.value).bits;
				case ExprKind::CharacterLit:
					return box(static_cast<Character>(expr->character_lit.value)).bits;
				case ExprKind::SymbolLit:
					return pool_ref_bits(intern_name(ConstTag::Symbol, expr->symbol_lit.name));
				case ExprKind::StringLit:
					return pool_ref_bits(intern_text(expr->loc, expr->string_lit.value));
				default:
					JETC_DIE(db, expr->loc, "codegen: not a literal (kind {})", expr->kind);
			}
		}

		uint16_t intern_constant(std::string& serialized)
		{
			if (auto it = pool_idx.find(serialized); it != pool_idx.end())
			{
				return it->second;
			}
			uint16_t idx = static_cast<uint16_t>(prog.pool.size());
			prog.pool.push_back(serialized);
			prog.pool_to_lambda.push_back(-1);
			pool_idx[serialized] = idx;
			return idx;
		}

		uint16_t intern_name(ConstTag t, std::string_view payload)
		{
			std::string serialized;
			serialized.push_back(static_cast<char>(t));
			serialized.append(payload.data(), payload.size());
			serialized.push_back(0);
			return intern_constant(serialized);
		}

		uint16_t intern_text(SourceLoc loc, std::string_view payload)
		{
			JETC_DIE_WHEN(db, loc, payload.size() > UINT32_MAX, "string literal is too long");
			uint32_t n_bytes = static_cast<uint32_t>(payload.size());

			std::string serialized;
			serialized.push_back(static_cast<char>(ConstTag::String));
			serialized.append(reinterpret_cast<const char*>(&n_bytes), sizeof(n_bytes));
			serialized.append(payload.data(), payload.size());
			return intern_constant(serialized);
		}

		uint16_t intern_global_name(std::string_view name)
		{
			return intern_name(ConstTag::GlobalName, name);
		}

		void emit_ret(SourceLoc loc, uint16_t src)
		{
			LirInst i = inst(Opcode::ret);
			i.u.ret.src = src;
			emit(loc, i);
		}

		uint16_t emit_sequence_value(SourceLoc empty_loc, Slice<Expr*>& forms)
		{
			uint32_t form_count = forms.size();
			if (form_count == 0)
			{
				uint16_t result_reg = alloc_reg(empty_loc);
				emit_ldi(empty_loc, result_reg, Atom{}.bits);
				return result_reg;
			}
			for (uint32_t i = 0; i + 1 < form_count; ++i)
			{
				emit_ignoring_result(forms[i]);
			}
			return emit_to_any_reg(forms[form_count - 1]);
		}

		void emit_sequence_to(SourceLoc loc, Slice<Expr*>& forms, uint16_t dst)
		{
			uint32_t form_count = forms.size();
			if (form_count == 0)
			{
				emit_ldi(loc, dst, Atom{}.bits);
				return;
			}
			for (uint32_t i = 0; i + 1 < form_count; ++i)
			{
				emit_ignoring_result(forms[i]);
			}
			emit_to_reg(forms[form_count - 1], dst);
		}

		static bool is_effect_noop(Expr* expr)
		{
			switch (expr->kind)
			{
				case ExprKind::NumberLit:
				case ExprKind::StringLit:
				case ExprKind::BooleanLit:
				case ExprKind::CharacterLit:
				case ExprKind::SymbolLit:
				case ExprKind::UnknownLit:
				case ExprKind::VarRef:
				case ExprKind::PrimRef:
					return true;
				default:
					return false;
			}
		}

		void emit_ignoring_result(Expr* expr)
		{
			if (is_effect_noop(expr))
			{
				return;
			}
			switch (expr->kind)
			{
				case ExprKind::Let:
					emit_let_ignoring_result(expr);
					return;
				case ExprKind::If:
					emit_if(expr, std::nullopt);
					return;
				case ExprKind::IterNext:
					emit_iter_next(expr, std::nullopt);
					return;
				default:
				{
					uint16_t temp_reg = emit_to_any_reg(expr);
					release_if_temp(temp_reg);
					return;
				}
			}
		}

		void emit_prologue(Expr* lambda)
		{
			for (uint32_t i = 0; i < lambda->lambda.params.size(); ++i)
			{
				if (needs_slot(lambda, i))
				{
					emit_box(lambda->loc, narrow_or_die<uint16_t>(db, lambda->loc, i));
				}
			}
		}

		uint16_t emit_lifted_lambda(Expr* expr)
		{
			uint32_t idx = static_cast<uint32_t>(prog.lambdas.size());
			prog.lambdas.emplace_back();
			prog.lambdas[idx].loc = expr->loc;
			prog.lambdas[idx].is_variadic = expr->lambda.is_variadic;
			prog.lambdas[idx].n_params = expr->lambda.params.size();
			prog.lambdas[idx].lambda_name = expr->lambda.lambda_name;
			size_t n_named = expr->lambda.params.size() + (expr->lambda.is_variadic ? 1 : 0);
			prog.lambdas[idx].reg_floor = n_named;

			outer_lambdas.push_back(expr);
			lambda_stack.push_back(idx);
			emit_prologue(expr);
			uint16_t result_reg = emit_sequence_value(expr->loc, expr->lambda.body);
			emit_ret(expr->loc, result_reg);
			lambda_stack.pop_back();
			outer_lambdas.pop_back();

			// The slot must be reserved after the body completes: the body's
			// constants and nested lambda entries take lower pool indices.
			uint16_t slot = static_cast<uint16_t>(prog.pool.size());
			prog.pool.emplace_back();
			prog.pool_to_lambda.push_back(static_cast<int32_t>(idx));
			prog.lambdas[idx].pool_slot = slot;
			return slot;
		}

		void emit_capture_recipe(Expr* inner)
		{
			Expr* current = outer_lambdas.back();
			Slice<UpvalueRef>& ups = inner->lambda.upvalues;
			for (uint32_t i = 0; i < ups.size(); ++i)
			{
				UpvalueRef u = ups[i];
				ResolvedBinding rb{.lambda = u.owner, .breadth = u.breadth};
				OP_make_closure_capture cap{};
				if (rb.lambda == current)
				{
					cap.src = static_cast<uint8_t>(CaptureSource::Local);
					cap.idx = physical(narrow_or_die<uint16_t>(db, inner->loc, rb.breadth));
				}
				else
				{
					std::optional<uint16_t> found =
						find_upvalue(current, rb.lambda, static_cast<uint32_t>(rb.breadth));
					JETC_DIE_UNLESS(db, inner->loc, found, "codegen: upvalue not in parent's upvalue list");
					cap.src = static_cast<uint8_t>(CaptureSource::Upvalue);
					cap.idx = *found;
				}
				current_lambda().captures.push_back(cap);
			}
		}

		void emit_lambda_value(Expr* expr, uint16_t dst)
		{
			uint16_t pool_index = emit_lifted_lambda(expr);
			if (expr->lambda.upvalues.empty())
			{
				emit_ldi_pool(expr->loc, dst, pool_index);
				return;
			}
			LirInst i = inst(Opcode::clo);
			i.u.closure.dst = dst;
			i.u.closure.pool_idx = pool_index;
			i.u.closure.first_capture = narrow_or_die<uint16_t>(db, expr->loc, current_lambda().captures.size());
			i.u.closure.n_captures = narrow_or_die<uint16_t>(db, expr->loc, expr->lambda.upvalues.size());
			emit_capture_recipe(expr);
			emit(expr->loc, i);
		}

		Compiler::OpSelection selection(Expr* expr, const char* what)
		{
			JETC_DIE_WHEN(db, expr->loc, !db.selected_ops_[expr->id], "codegen: {} without selection", what);
			Compiler::OpSelection sel = *db.selected_ops_[expr->id];
			// Single read point for selections: these payloads name an unboxed
			// local register (for ldc/stcb/ldcb the same field holds an upvalue
			// index).
			switch (sel.op)
			{
				case Opcode::mov:
				case Opcode::ldb:
				case Opcode::stb:
					sel.u.var.addr = physical(sel.u.var.addr);
					break;
				case Opcode::cl0:
					sel.u.call_ic_atom.idx = physical(sel.u.call_ic_atom.idx);
					break;
				default:
					break;
			}
			return sel;
		}

		uint16_t emit_set_bang(Expr* expr)
		{
			Compiler::OpSelection sel = selection(expr, "set!");
			switch (sel.op)
			{
				case Opcode::mov:
				{
					emit_to_reg(expr->set_bang.value, sel.u.var.addr);
					return sel.u.var.addr;
				}
				case Opcode::stb:
				case Opcode::stcb:
				{
					uint16_t value_reg = emit_to_any_reg(expr->set_bang.value);
					emit_store(expr->loc, sel.op, sel.u.var.addr, value_reg);
					// Like emit_set_ref, the value register stays alive for the
					// caller: emit_to_reg moves it into dst before releasing, and
					// emit_to_any_reg returns it still marked as a temp.
					return value_reg;
				}
				default:
					JETC_DIE(db, expr->loc, "codegen: unexpected set! selection {}", sel.op);
			}
		}

		uint16_t emit_set_ref(Expr* expr)
		{
			Compiler::OpSelection sel = selection(expr, "SetRef");
			LirInst i = inst(sel.op);
			uint16_t obj = emit_to_any_reg(expr->set_ref.obj);
			bool literal_key{is_iform(sel.op)};
			if (literal_key)
			{
				i.u.field_imm.obj = obj;
				i.u.field_imm.key = literal_imm(expr->set_ref.key);
			}
			else
			{
				i.u.field.obj = obj;
				i.u.field.key = emit_to_any_reg(expr->set_ref.key);
			}
			uint16_t v = emit_to_any_reg(expr->set_ref.value);
			if (literal_key)
			{
				i.u.field_imm.val = v;
			}
			else
			{
				i.u.field.val = v;
			}
			emit(expr->loc, i);
			release_if_temp(obj);
			if (!literal_key)
			{
				release_if_temp(i.u.field.key);
			}
			return v;
		}

		void emit_field_get(Expr* expr, Compiler::OpSelection sel, Expr* receiver, Expr* key,
												uint16_t dst, Expr* fallback = nullptr)
		{
			LirInst i = inst(sel.op);
			uint16_t obj = emit_to_any_reg(receiver);
			bool literal_key{is_iform(sel.op)};
			if (literal_key)
			{
				i.u.field_imm.dst = dst;
				i.u.field_imm.obj = obj;
				i.u.field_imm.key = literal_imm(key);
			}
			else
			{
				i.u.field.dst = dst;
				i.u.field.obj = obj;
				i.u.field.key = emit_to_any_reg(key);
			}
			uint16_t dfl = 0;
			if (fallback)
			{
				dfl = emit_to_any_reg(fallback);
				if (literal_key)
				{
					i.u.field_imm.val = dfl;
				}
				else
				{
					i.u.field.val = dfl;
				}
			}
			else if (sel.op == Opcode::ldk)
			{
				LirLambda& lambda{current_lambda()};
				if (lambda.producer && i.u.field.key == lambda.producer.dst && i.u.field.obj != lambda.producer.dst
				    && (key == lambda.producer.expr
				        || (lambda.producer.binding && key->kind == ExprKind::VarRef
				            && binding_key(db.binding(key)) == *lambda.producer.binding)))
				{
					unboxed_float_strip_store(lambda.code[lambda.producer.inst_idx]);
					i.op = Opcode::ldkd0;
				}
			}
			emit(expr->loc, i);
			release_if_temp(obj);
			if (!literal_key)
			{
				release_if_temp(i.u.field.key);
			}
			if (fallback)
			{
				release_if_temp(dfl);
			}
		}

		void emit_window_args(Slice<Expr*>& args, uint16_t w)
		{
			for (uint32_t i = 0; i < args.size(); ++i)
			{
				emit_to_reg(args[i], static_cast<uint16_t>(w + i));
			}
		}

		bool is_binding_ref(Expr* e, Expr* owner, size_t breadth)
		{
			if (e->kind != ExprKind::VarRef)
			{
				return false;
			}
			Compiler::OpSelection sel = selection(e, "var access");
			ResolvedBinding rb = db.binding(e);
			return sel.op == Opcode::mov && rb == ResolvedBinding{owner, breadth};
		}

		std::optional<uint16_t> window_slot(Expr* e, Expr* owner, size_t breadth,
																				bool allow_self_tail = false)
		{
			if (e->kind != ExprKind::Call)
			{
				return std::nullopt;
			}
			Compiler::OpSelection sel = selection(e, "Call");
			if (!is_call_shaped(sel.op) || (sel.op == Opcode::cst && !allow_self_tail))
			{
				return std::nullopt;
			}
			for (size_t i = 0; i < e->call.args.size(); ++i)
			{
				if (is_binding_ref(e->call.args[i], owner, breadth))
				{
					if (sel.op == Opcode::cst)
					{
						for (size_t j = 0; j < e->call.args.size(); ++j)
						{
							if (j != i && is_binding_ref(e->call.args[j], owner, i))
							{
								uint16_t temp = alloc_reg(e->loc);
								emit_mov(e->loc, temp, narrow_or_die<uint16_t>(db, e->loc, i));
								self_tail_saves.emplace(
									e->id, SelfTailSave{narrow_or_die<uint16_t>(db, e->loc, i), temp});
								break;
							}
						}
						return narrow_or_die<uint16_t>(db, e->loc, i);
					}
					return narrow_or_die<uint16_t>(db, e->loc, claim_call_window(e, e->call.args.size()) + i);
				}
			}
			return std::nullopt;
		}

		void emit_let_bindings(Expr* expr, std::vector<uint16_t>& owned)
		{
			uint32_t sb = expr->let.slot_base;
			uint32_t count = expr->let.names.size();
			for (uint32_t i = 0; i < count; ++i)
			{
				uint16_t breadth = narrow_or_die<uint16_t>(db, expr->loc, sb + i);
				if (db.control_test_bindings_.contains(binding_key({expr->let.owner, breadth})))
				{
					continue;
				}
				Expr* val = expr->let.vals[i];
				if (needs_slot(expr->let.owner, breadth))
				{
					uint16_t home = alloc_reg(expr->loc);
					current_lambda().phys_home[breadth] = home;
					owned.push_back(breadth);
					emit_to_reg(val, home);
					continue;
				}
				// ANF nests hoists, so a value is often a let-chain around the
				// expression that produces it: emit the inner bindings here and
				// coalesce home with the terminal itself. Chain homes release at
				// the outer `let` exit: the terminal consumes them after the inner
				// emit_let_bindings returns.
				while (val->kind == ExprKind::Let && val->let.body.size() == 1)
				{
					emit_let_bindings(val, owned);
					val = val->let.body[0];
				}
				if (val->kind == ExprKind::Call)
				{
					if (Compiler::OpSelection sel = selection(val, "Call"); is_if_cmp(sel.op))
					{
						continue;
					}
					else if (is_call_shaped(sel.op) && sel.op != Opcode::cst)
					{
						current_lambda().phys_home[breadth] = *emit_call(val, sel);
						owned.push_back(breadth);
						continue;
					}
				}
				if (val->kind == ExprKind::VarRef)
				{
					ResolvedBinding source = db.binding(val);
					if (Compiler::OpSelection sel = selection(val, "var access"); sel.op == Opcode::mov
							&& !expr->let.owner->lambda.reassigned_after_init_locals[breadth]
							&& !source.lambda->lambda.reassigned_after_init_locals[source.breadth])
					{
						current_lambda().phys_home[breadth] = sel.u.var.addr;
						continue;
					}
				}
				bool anf_temp = is_anf_temp(expr->let.names[i]);
				if (anf_temp && !db.binding_used(expr->let.owner, breadth))
				{
					emit_ignoring_result(val);
					continue;
				}
				if (anf_temp)
				{
					if (std::optional<uint16_t> target = sink_target(expr, expr->let.owner, breadth); target)
					{
						uint32_t uses = db.binding_use_count(expr->let.owner, breadth);
						JETC_DIE_WHEN(db, expr->loc, uses != 1,
													"codegen: sunk temporary has {} uses, expected exactly 1", uses);
						current_lambda().phys_home[breadth] = *target;
						emit_to_reg(val, *target);
						continue;
					}
				}
				owned.push_back(breadth);
				uint16_t home = alloc_reg(expr->loc);
				current_lambda().phys_home[breadth] = home;
				emit_to_reg(val, home);
				unboxed_float_mark_binding(expr->let.owner, breadth, home);
			}
			for (uint32_t i = 0; i < count; ++i)
			{
				if (needs_slot(expr->let.owner, sb + i))
				{
					emit_box(expr->loc, physical(narrow_or_die<uint16_t>(db, expr->loc, sb + i)));
				}
			}
		}

		void release_let_homes(const std::vector<uint16_t>& owned)
		{
			for (uint16_t breadth : owned)
			{
				uint16_t home = physical(breadth);
				current_lambda().phys_home.erase(breadth);
				release_reg(home);
			}
		}

		void emit_let(Expr* expr, uint16_t dst)
		{
			std::vector<uint16_t> owned;
			emit_let_bindings(expr, owned);
			emit_sequence_to(expr->loc, expr->let.body, dst);
			release_let_homes(owned);
		}

		void emit_let_ignoring_result(Expr* expr)
		{
			std::vector<uint16_t> owned;
			emit_let_bindings(expr, owned);
			for (Expr* form : expr->let.body)
			{
				emit_ignoring_result(form);
			}
			release_let_homes(owned);
		}

		std::optional<uint16_t> sink_target(Expr* let_expr, Expr* owner, size_t breadth)
		{
			Expr* cur = let_expr;
			bool direct = true;
			while (cur->let.body.size() == 1)
			{
				cur = cur->let.body[0];
				if (cur->kind != ExprKind::Let)
				{
					return window_slot(cur, owner, breadth, direct);
				}
				direct = false;
				for (uint32_t i = 0; i < cur->let.vals.size(); ++i)
				{
					if (std::optional<uint16_t> w = window_slot(cur->let.vals[i], owner, breadth); w)
					{
						return w;
					}
				}
			}
			return std::nullopt;
		}

		std::optional<uint16_t> emit_call(Expr* expr, Compiler::OpSelection sel)
		{
			bool tail = db.is_tail(expr);
			uint16_t nargs = narrow_or_die<uint16_t>(db, expr->loc, expr->call.args.size());

			LirInst i = inst(sel.op);
			std::optional<uint16_t> callee_temp;
			switch (sel.op)
			{
				case Opcode::rst:
				case Opcode::coro:
				{
					// Two slots for one argument: slot 0 roots the escape or coroutine, slot 1
					// carries the body closure in and the result out.
					uint16_t w = alloc_window(expr->loc, 2);
					uint16_t result = narrow_or_die<uint16_t>(db, expr->loc, w + 1);
					emit_to_reg(expr->call.args[0], result);
					i.u.call.width = w;
					i.u.call.nargs = 1;
					emit(expr->loc, i);
					// Slot 0 roots the escape or coroutine only while the op runs
					// (vm.cc op_rst / op_coro); the result arrives in slot 1.
					release_reg(w);
					return result;
				}
				case Opcode::cst:
				{
					std::vector<std::optional<uint16_t>> src_reg(nargs, std::nullopt);
					for (uint16_t k = 0; k < nargs; ++k)
					{
						if (Expr* arg = expr->call.args[k]; arg->kind == ExprKind::VarRef)
						{
							if (Compiler::OpSelection arg_sel = selection(arg, "self tail call arg");
									arg_sel.op == Opcode::mov)
							{
								src_reg[k] = arg_sel.u.var.addr;
							}
						}
					}
					std::unordered_map<uint16_t, uint16_t> saved;
					if (auto early_save = self_tail_saves.find(expr->id);
							early_save != self_tail_saves.end())
					{
						saved[early_save->second.target] = early_save->second.temp;
					}
					for (uint16_t k = 0; k < nargs; ++k)
					{
						if (std::optional<uint16_t> src = src_reg[k];
								src && *src < nargs && *src != k && src_reg[*src] != *src)
						{
							if (saved.find(*src) == saved.end())
							{
								uint16_t t = alloc_reg(expr->loc);
								emit_mov(expr->loc, t, *src);
								saved[*src] = t;
							}
						}
					}
					for (uint16_t k = 0; k < nargs; ++k)
					{
						std::optional<uint16_t> src = src_reg[k];
						auto saved_src = src ? saved.find(*src) : saved.end();
						if (src && *src == k)
						{
							continue;
						}
						if (saved_src != saved.end())
						{
							emit_mov(expr->loc, k, saved_src->second);
						}
						else
						{
							emit_to_reg(expr->call.args[k], k);
						}
					}
					i.u.call.width = 0;
					i.u.call.nargs = nargs;
					emit(expr->loc, i);
					for (const std::pair<const uint16_t, uint16_t>& save : saved)
					{
						release_reg(save.second);
					}
					self_tail_saves.erase(expr->id);
					return std::nullopt;
				}
				case Opcode::ccb0:
					i.op = tail ? Opcode::ccbt0 : Opcode::ccb0;
					i.u.call.upvalue_idx = sel.u.call_ic_slot.upvalue_idx;
					break;
				case Opcode::cl0:
					i.op = tail ? Opcode::clt0 : Opcode::cl0;
					i.u.call.idx = sel.u.call_ic_atom.idx;
					break;
				case Opcode::cc0:
					i.op = tail ? Opcode::cct0 : Opcode::cc0;
					i.u.call.idx = sel.u.call_ic_atom.idx;
					break;
				case Opcode::cs0:
					JETC_DIE_WHEN(db, expr->loc, tail,
												"codegen: self direct call in tail position escaped recur");
					break;
				case Opcode::c:
					i.op = tail ? Opcode::ct : Opcode::c;
					callee_temp = emit_to_any_reg(expr->call.proc);
					i.u.call.callee = *callee_temp;
					break;
				default:
					JETC_DIE(db, expr->loc, "codegen: unexpected Call selection {}", sel.op);
			}

			uint16_t w = claim_call_window(expr, nargs);
			emit_window_args(expr->call.args, w);
			i.u.call.width = w;
			i.u.call.nargs = nargs;
			emit(expr->loc, i);
			if (callee_temp)
			{
				release_if_temp(*callee_temp);
			}
			for (uint16_t slot = 1; slot < nargs; ++slot)
			{
				release_reg(narrow_or_die<uint16_t>(db, expr->loc, w + slot));
			}
			return w;
		}

		uint16_t emit_apply(Expr* expr)
		{
			uint16_t w = alloc_window(expr->loc, 2);
			emit_to_reg(expr->apply.proc, w);
			emit_to_reg(expr->apply.args, static_cast<uint16_t>(w + 1));
			LirInst i = inst(Opcode::app);
			i.u.call.width = w;
			emit(expr->loc, i);
			release_reg(narrow_or_die<uint16_t>(db, expr->loc, w + 1));
			return w;
		}

		void emit_branches(SourceLoc loc, uint32_t alt_label, Expr* consequent, Expr* alternate, std::optional<uint16_t> dst)
		{
			if (dst)
			{
				uint32_t end_label = prog.next_label++;
				emit_to_reg(consequent, *dst);
				emit_label(loc, Opcode::skp, end_label);
				emit_label(loc, Opcode::loc, alt_label);
				if (alternate)
				{
					emit_to_reg(alternate, *dst);
				}
				else
				{
					emit_ldi(loc, *dst, Atom{}.bits);
				}
				emit_label(loc, Opcode::loc, end_label);
				return;
			}

			emit_ignoring_result(consequent);
			if (!alternate || is_effect_noop(alternate))
			{
				emit_label(loc, Opcode::loc, alt_label);
				return;
			}

			uint32_t end_label = prog.next_label++;
			emit_label(loc, Opcode::skp, end_label);
			emit_label(loc, Opcode::loc, alt_label);
			emit_ignoring_result(alternate);
			emit_label(loc, Opcode::loc, end_label);
		}

		static bool is_known_false(Expr* expr)
		{
			return expr->kind == ExprKind::BooleanLit && !expr->boolean_lit.value;
		}

		static bool is_known_truthy(Expr* expr)
		{
			switch (expr->kind)
			{
				case ExprKind::BooleanLit:
					return expr->boolean_lit.value;
				case ExprKind::NumberLit:
				case ExprKind::StringLit:
				case ExprKind::CharacterLit:
				case ExprKind::SymbolLit:
				case ExprKind::UnknownLit:
					return true;
				default:
					return false;
			}
		}

		uint64_t call_imm(Expr* call)
		{
			// 1-arg `eqi`/`beqi` comes from lowering `(null? x)`.
			return call->call.args.size() == 1
				? box(EmptyList{}).bits
				: literal_imm(call->call.args[1]);
		}

		void emit_branch_if_false(SourceLoc loc, Expr* expr, Expr* fused_cmp, uint32_t target_label)
		{
			Expr* comparison = fused_cmp;
			Opcode cmp_op = Opcode::bn;
			if (comparison)
			{
				cmp_op = selection(comparison, "fused test").op;
			}
			else if (expr->kind == ExprKind::Call)
			{
				Opcode call_op = selection(expr, "Call").op;
				if (is_if_cmp(call_op))
				{
					comparison = expr;
					cmp_op = call_op;
				}
				else if (std::optional<Opcode> fused = OPCODE_INFO[static_cast<size_t>(call_op)].branch_fusion; fused)
				{
					comparison = expr;
					cmp_op = *fused;
				}
			}

			if (comparison)
			{
				LirInst instruction = inst(cmp_op);
				instruction.u.if_cmp.id = target_label;
				instruction.u.if_cmp.lhs = emit_to_any_reg(comparison->call.args[0]);
				bool cmp_imm{is_iform(cmp_op)};
				if (cmp_imm)
				{
					instruction.u.if_cmp_imm.imm = call_imm(comparison);
				}
				else
				{
					instruction.u.if_cmp.rhs = emit_to_any_reg(comparison->call.args[1]);
				}
				emit(loc, instruction);
				release_if_temp(instruction.u.if_cmp.lhs);
				if (!cmp_imm)
				{
					release_if_temp(instruction.u.if_cmp.rhs);
				}
				return;
			}

			uint16_t test_reg = emit_to_any_reg(expr);
			emit_label(loc, Opcode::bn, target_label, test_reg);
			release_if_temp(test_reg);
		}

		void emit_if_test(Expr* if_expr, uint32_t true_label, uint32_t false_label, bool fall_through_true)
		{
			if (std::unordered_map<ExprId, Expr*>::iterator control = db.control_tests_.find(if_expr->id);
					control != db.control_tests_.end())
			{
				emit_test(control->second, true_label, false_label, fall_through_true);
				return;
			}

			if (std::unordered_map<ExprId, Expr*>::iterator fused = db.branch_fusions_.find(if_expr->id);
					fused != db.branch_fusions_.end())
			{
				emit_branch_if_false(if_expr->loc, if_expr->if_.test, fused->second, false_label);
				if (!fall_through_true)
				{
					emit_label(if_expr->loc, Opcode::skp, true_label);
				}
				return;
			}

			emit_test(if_expr->if_.test, true_label, false_label, fall_through_true);
		}

		void emit_test_or_truthy(
			SourceLoc loc, Expr* expr, uint32_t true_label, uint32_t false_label, bool fall_through_true)
		{
			if (expr)
			{
				emit_test(expr, true_label, false_label, fall_through_true);
			}
			else if (!fall_through_true)
			{
				emit_label(loc, Opcode::skp, true_label);
			}
		}

		void emit_test(Expr* expr, uint32_t true_label, uint32_t false_label, bool fall_through_true)
		{
			if (is_known_false(expr))
			{
				if (fall_through_true)
				{
					emit_label(expr->loc, Opcode::skp, false_label);
				}
				return;
			}
			if (is_known_truthy(expr))
			{
				if (!fall_through_true)
				{
					emit_label(expr->loc, Opcode::skp, true_label);
				}
				return;
			}

			if (expr->kind == ExprKind::Let)
			{
				std::vector<uint16_t> owned;
				emit_let_bindings(expr, owned);
				uint32_t form_count = expr->let.body.size();
				if (form_count == 0)
				{
					emit_test_or_truthy(expr->loc, nullptr, true_label, false_label, fall_through_true);
				}
				else
				{
					for (uint32_t idx = 0; idx + 1 < form_count; ++idx)
					{
						emit_ignoring_result(expr->let.body[idx]);
					}
					emit_test(expr->let.body[form_count - 1], true_label, false_label, fall_through_true);
				}
				release_let_homes(owned);
				return;
			}

			if (expr->kind == ExprKind::If)
			{
				Expr* consequent = expr->if_.consequent;
				Expr* alternate = expr->if_.alternate;
				bool or_self_ref = db.is_or_self_ref(expr);

				bool cons_is_true = or_self_ref || is_known_truthy(consequent);
				bool cons_is_false = !or_self_ref && is_known_false(consequent);
				bool alt_is_true = (alternate == nullptr) || is_known_truthy(alternate);
				bool alt_is_false = (alternate != nullptr) && is_known_false(alternate);

				if (cons_is_false && alt_is_true)
				{
					emit_if_test(expr, false_label, true_label, !fall_through_true);
					return;
				}
				if (alt_is_false)
				{
					uint32_t cons_label = prog.next_label++;
					emit_if_test(expr, cons_label, false_label, true);
					emit_label(expr->loc, Opcode::loc, cons_label);
					emit_test(consequent, true_label, false_label, fall_through_true);
					return;
				}
				if (cons_is_true)
				{
					uint32_t alt_label = prog.next_label++;
					emit_if_test(expr, true_label, alt_label, false);
					emit_label(expr->loc, Opcode::loc, alt_label);
					emit_test_or_truthy(expr->loc, alternate, true_label, false_label, fall_through_true);
					return;
				}

				uint32_t cons_label = prog.next_label++;
				uint32_t alt_label = prog.next_label++;
				emit_if_test(expr, cons_label, alt_label, true);
				emit_label(expr->loc, Opcode::loc, cons_label);
				emit_test(consequent, true_label, false_label, true);
				emit_label(expr->loc, Opcode::skp, true_label);
				emit_label(expr->loc, Opcode::loc, alt_label);
				emit_test_or_truthy(expr->loc, alternate, true_label, false_label, fall_through_true);
				return;
			}

			emit_branch_if_false(expr->loc, expr, nullptr, false_label);
			if (!fall_through_true)
			{
				emit_label(expr->loc, Opcode::skp, true_label);
			}
		}

		void emit_if(Expr* expr, std::optional<uint16_t> dst)
		{
			uint32_t true_label = prog.next_label++;
			uint32_t alt_label = prog.next_label++;
			emit_if_test(expr, true_label, alt_label, true);
			emit_label(expr->loc, Opcode::loc, true_label);
			emit_branches(expr->loc, alt_label, expr->if_.consequent, expr->if_.alternate, dst);
		}

		void emit_iter_next(Expr* expr, std::optional<uint16_t> dst)
		{
			Compiler::OpSelection sel = selection(expr, "IterNext");
			uint32_t alt_label = prog.next_label++;
			std::vector<uint16_t> iter_homes;
			for (size_t idx = 0; idx < expr->iter_next.names.size(); ++idx)
			{
				uint16_t breadth = narrow_or_die<uint16_t>(db, expr->loc, expr->iter_next.slot_base + idx);
				iter_homes.push_back(alloc_reg(expr->loc));
				current_lambda().phys_home[breadth] = iter_homes.back();
			}
			LirInst instruction = inst(sel.op);
			instruction.u.iter.id = alt_label;
			uint16_t cursor_reg = emit_to_any_reg(expr->iter_next.cursor);
			instruction.u.iter.cursor = cursor_reg;
			instruction.u.iter.dst0 = iter_homes[0];
			if (iter_homes.size() == 2)
			{
				instruction.u.iter.dst1 = iter_homes[1];
			}
			emit(expr->loc, instruction);
			release_if_temp(cursor_reg);
			for (size_t idx = 0; idx < expr->iter_next.names.size(); ++idx)
			{
				if (needs_slot(expr->iter_next.owner, expr->iter_next.slot_base + idx))
				{
					emit_box(expr->loc, iter_homes[idx]);
				}
			}

			emit_branches(expr->loc, alt_label, expr->iter_next.consequent, expr->iter_next.alternate, dst);

			for (size_t idx = 0; idx < expr->iter_next.names.size(); ++idx)
			{
				current_lambda().phys_home.erase(
					narrow_or_die<uint16_t>(db, expr->loc, expr->iter_next.slot_base + idx));
				release_reg(iter_homes[idx]);
			}
		}

		void emit_program(Program& program)
		{
			prog.lambdas.emplace_back();
			if (!program.forms.empty())
			{
				prog.lambdas[0].loc = program.forms[0]->loc;
			}
			// Toplevel defines are bare `set!` forms whose breadths are the frame
			// prefix [0, toplevel_names_.ordered.size()): allocate their homes
			// once and box needs_slot ones at entry, like params.
			size_t n_defines = db.toplevel_names_.ordered.size();
			SourceLoc define_loc = prog.lambdas[0].loc;
			for (size_t i = 0; i < n_defines; ++i)
			{
				uint16_t home = alloc_reg(define_loc);
				prog.lambdas[0].phys_home[narrow_or_die<uint16_t>(db, define_loc, i)] = home;
				if (needs_slot(db.toplevel_lambda_, i))
				{
					emit_box(define_loc, home);
				}
			}
			uint16_t r = emit_sequence_value(prog.lambdas[0].loc, program.forms);
			emit_ret(prog.lambdas[0].loc, r);
		}

		bool is_call_shaped(Opcode op)
		{
			return OPCODE_INFO[static_cast<size_t>(op)].is_call_shaped;
		}

		bool is_iform(Opcode op)
		{
			return OPCODE_INFO[static_cast<size_t>(op)].is_iform;
		}

		bool is_if_cmp(Opcode op)
		{
			return OPCODE_INFO[static_cast<size_t>(op)].is_if_cmp;
		}

		uint16_t emit_to_any_reg(Expr* expr)
		{
			switch (expr->kind)
			{
				case ExprKind::VarRef:
				{
					if (Compiler::OpSelection sel = selection(expr, "var access"); sel.op == Opcode::mov)
					{
						return sel.u.var.addr;
					}
					break;
				}

				case ExprKind::Call:
				{
					if (Compiler::OpSelection sel = selection(expr, "Call"); is_call_shaped(sel.op))
					{
						std::optional<uint16_t> result = emit_call(expr, sel);
						JETC_DIE_WHEN(db, expr->loc, !result, "codegen: self-tail call in operand position");
						mark_temp(*result);
						return *result;
					}
					break;
				}

				case ExprKind::Apply:
				{
					uint16_t result = emit_apply(expr);
					mark_temp(result);
					return result;
				}

				case ExprKind::SetBang:
					return emit_set_bang(expr);

				case ExprKind::SetRef:
					return emit_set_ref(expr);

				default:
					break;
			}
			uint16_t t = alloc_reg(expr->loc);
			emit_to_reg(expr, t);
			mark_temp(t);
			return t;
		}

		void emit_to_reg(Expr* expr, uint16_t dst)
		{
			switch (expr->kind)
			{
				case ExprKind::NumberLit:
				case ExprKind::BooleanLit:
				case ExprKind::CharacterLit:
					emit_ldi(expr->loc, dst, literal_imm(expr));
					break;

				case ExprKind::StringLit:
					emit_ldi_pool(expr->loc, dst, intern_text(expr->loc, expr->string_lit.value));
					break;

				case ExprKind::SymbolLit:
					emit_ldi_pool(expr->loc, dst, intern_name(ConstTag::Symbol, expr->symbol_lit.name));
					break;

				case ExprKind::UnknownLit:
					emit_ldi(expr->loc, dst, Atom{}.bits);
					break;

				case ExprKind::PrimRef:
					emit_ldi_pool(expr->loc, dst, intern_global_name(expr->prim_ref.name));
					break;

				case ExprKind::VarRef:
				{
					Compiler::OpSelection sel = selection(expr, "var access");
					switch (sel.op)
					{
						case Opcode::mov:
							emit_mov(expr->loc, dst, sel.u.var.addr);
							break;
						case Opcode::ldb:
							[[fallthrough]];
						case Opcode::ldc:
						case Opcode::ldcb:
							emit_load(expr->loc, sel.op, dst, sel.u.var.addr);
							break;
						default:
							JETC_DIE(db, expr->loc, "codegen: unexpected var selection {}", sel.op);
					}
					break;
				}

				case ExprKind::Call:
				{
					Compiler::OpSelection sel = selection(expr, "Call");
					switch (sel.op)
					{
						case Opcode::trunc:
						case Opcode::car:
						case Opcode::cdr:
						case Opcode::sqrt:
						case Opcode::sqr:
						case Opcode::floor:
						case Opcode::round:
						case Opcode::ceil:
						{
							LirInst instruction{inst(sel.op)};
							instruction.u.arith = {dst, emit_to_any_reg(expr->call.args[0]), 0};
							emit_arithmetic(expr, instruction);
							release_if_temp(instruction.u.arith.lhs);
							break;
						}

						case Opcode::add:
						case Opcode::sub:
						case Opcode::mul:
						case Opcode::div:
						case Opcode::ash:
						case Opcode::band:
						case Opcode::min:
						case Opcode::max:
						case Opcode::cmp:
						case Opcode::eq:
						case Opcode::lt:
						case Opcode::le:
						case Opcode::gt:
						case Opcode::ge:
						case Opcode::addi:
						case Opcode::subi:
						case Opcode::muli:
						case Opcode::divi:
						case Opcode::ashi:
						case Opcode::bandi:
						case Opcode::mini:
						case Opcode::maxi:
						case Opcode::cmpi:
						case Opcode::eqi:
						case Opcode::lti:
						case Opcode::lei:
						case Opcode::gti:
						case Opcode::gei:
						{
							bool takes_imm{is_iform(sel.op)};
							LirInst i = inst(sel.op);
							i.u.arith.dst = dst;
							i.u.arith.lhs = emit_to_any_reg(expr->call.args[0]);
							if (takes_imm)
							{
								i.u.arith_imm.imm = call_imm(expr);
							}
							else
							{
								i.u.arith.rhs = emit_to_any_reg(expr->call.args[1]);
							}
							emit_arithmetic(expr, i);
							release_if_temp(i.u.arith.lhs);
							if (!takes_imm)
							{
								release_if_temp(i.u.arith.rhs);
							}
							break;
						}

						case Opcode::ldk:
						case Opcode::ldki:
						case Opcode::ldkm:
						case Opcode::ldkmi:
							emit_field_get(expr, sel, expr->call.args[0], expr->call.args[1], dst);
							break;
						case Opcode::ldkd:
						case Opcode::ldkdi:
							emit_field_get(expr, sel, expr->call.args[0], expr->call.args[1], dst,
														 expr->call.args[2]);
							break;

						default:
						{
							// A self-tail call jumps back to the lambda entry; it is
							// selected only in tail position, where dst is dead.
							if (std::optional<uint16_t> result = emit_call(expr, sel))
							{
								emit_mov(expr->loc, dst, *result);
								release_reg(*result);
							}
							break;
						}
					}
					break;
				}

				case ExprKind::Apply:
				{
					uint16_t result = emit_apply(expr);
					emit_mov(expr->loc, dst, result);
					release_reg(result);
					break;
				}

				case ExprKind::Lambda:
					emit_lambda_value(expr, dst);
					break;

				case ExprKind::SetBang:
				{
					uint16_t result = emit_set_bang(expr);
					emit_mov(expr->loc, dst, result);
					release_if_temp(result);
					break;
				}

				case ExprKind::SetRef:
				{
					uint16_t result = emit_set_ref(expr);
					emit_mov(expr->loc, dst, result);
					release_if_temp(result);
					break;
				}

				case ExprKind::IterNext:
					emit_iter_next(expr, dst);
					break;

				case ExprKind::Let:
					emit_let(expr, dst);
					break;

				case ExprKind::If:
					emit_if(expr, dst);
					break;

				default:
					JETC_DIE(db, expr->loc, "codegen: unhandled ExprKind {} (not ANF?)", expr->kind);
			}
		}
	};

	struct BytecodeEmitter
	{
		using SourceMaps = std::vector<std::vector<LambdaDebug::Line>>;

		Compiler& db;
		LirProgram& prog;

		// Rotate among JET_REPLICATE_N variants so distinct call sites
		// land on distinct asm dispatch tails (Ertl & Gregg 2003).
		size_t v_cus = 0;
		size_t v_cust = 0;
		size_t v_cl = 0;
		size_t v_clt = 0;
		size_t v_cu = 0;
		size_t v_cut = 0;
		size_t v_cself = 0;

		static size_t encoded_words(const LirInst& inst)
		{
			if (inst.op == Opcode::loc)
			{
				return 0;
			}
			if (inst.op == Opcode::clo)
			{
				return OPCODE_WORDS + op_words<OP_clo>() + clo_capture_words(inst.u.closure.n_captures);
			}
			return opcode_step(static_cast<uint8_t>(inst.op), nullptr);
		}

		void emit_raw(Bytecode& bc, const void* data, size_t size)
		{
			const uint8_t* p = static_cast<const uint8_t*>(data);
			bc.insert(bc.end(), p, p + size);
		}

		template <typename T>
		void emit_operand(std::vector<Code>& bc, const T& val)
		{
			if constexpr (!std::is_empty_v<T>)
			{
				size_t at = bc.size();
				bc.resize(at + op_words<T>());
				std::memcpy(bc.data() + at, &val, sizeof(T));
			}
		}

		void debug_section(SourceMaps& source_maps, Bytecode& out)
		{
			std::vector<uint32_t> file_ids;
			auto&& file_index = [&](uint32_t file) -> uint32_t
			{
				for (uint32_t i = 0; i < file_ids.size(); ++i)
				{
					if (file_ids[i] == file)
					{
						return i;
					}
				}
				JETC_DIE_UNLESS(
					db,
					SourceLoc::none(),
					file < db.file_table.size(),
					"codegen: unknown source file id {}",
					file
					);
				file_ids.push_back(file);
				return static_cast<uint32_t>(file_ids.size() - 1);
			};
			for (std::vector<LambdaDebug::Line>& lines : source_maps)
			{
				for (LambdaDebug::Line& e : lines)
				{
					e.file = file_index(e.file);
				}
			}

			// [u32 n_files][file names \0-terminated][u32 n_source_maps][per source map: u32 n_entries]
			// [{u32 off, u32 line, u32 file}...]
			uint32_t n_files = static_cast<uint32_t>(file_ids.size());
			emit_raw(out, &n_files, sizeof(n_files));
			for (uint32_t id : file_ids)
			{
				out.insert(out.end(), db.file_table[id].begin(), db.file_table[id].end());
				out.push_back('\0');
			}
			uint32_t n_source_maps = static_cast<uint32_t>(source_maps.size());
			emit_raw(out, &n_source_maps, sizeof(n_source_maps));
			for (const std::vector<LambdaDebug::Line>& lines : source_maps)
			{
				uint32_t n_entries = static_cast<uint32_t>(lines.size());
				emit_raw(out, &n_entries, sizeof(n_entries));
				for (const LambdaDebug::Line& record : lines)
				{
					emit_raw(out, &record, sizeof(record));
				}
			}
		}

		void emit_opcode(std::vector<Code>& bc, Opcode op)
		{
			bc.push_back(static_cast<Code>(op));
		}

		void emit_replicated(std::vector<Code>& bc, Opcode base, size_t& counter)
		{
			int offset = static_cast<int>(counter++ % JET_REPLICATE_N);
			emit_opcode(bc, static_cast<Opcode>(static_cast<int>(base) + offset));
		}

		size_t label_target(SourceLoc loc, std::unordered_map<uint32_t, size_t>& label_pos, uint32_t id)
		{
			auto it = label_pos.find(id);
			JETC_DIE_WHEN(db, loc, it == label_pos.end(), "lir emit: unresolved label {}", id);
			return it->second;
		}

		std::vector<LambdaDebug::Line> fill_lambda_entry(uint16_t slot, std::vector<Code>& code_section)
		{
			// Pool entry: [tag=Lambda][PoolLambda header][name\0]
			// Lambda code is appended to code_section on a 64-byte (8-word) boundary.
			LirLambda& L = prog.lambdas[static_cast<uint32_t>(prog.pool_to_lambda[slot])];
			std::vector<LambdaDebug::Line> lines;
			std::vector<Code> body = emit_code(L, lines);

			while (code_section.size() % 8 != 0)
			{
				code_section.push_back(0);
			}
			uint64_t code_word_off = code_section.size();
			code_section.insert(code_section.end(), body.begin(), body.end());

			PoolLambda header{static_cast<uint8_t>(L.is_variadic),
												L.is_variadic ? 0 : narrow_or_die<uint32_t>(db, L.loc, L.n_params),
												narrow_or_die<uint16_t>(db, L.loc, L.frame_regs()),
												code_word_off,
												static_cast<uint64_t>(body.size())};
			std::string entry;
			entry.push_back(static_cast<char>(ConstTag::Lambda));
			entry.append(reinterpret_cast<char*>(&header), sizeof(header));
			if (!L.lambda_name.empty())
			{
				entry.append(L.lambda_name.data(), L.lambda_name.size());
			}
			entry.push_back('\0');
			prog.pool[slot] = std::move(entry);
			return lines;
		}

		std::vector<Code> emit_code(LirLambda& L, std::vector<LambdaDebug::Line>& lines)
		{
			size_t write = 0;
			for (size_t read = 0; read < L.code.size(); ++read)
			{
				if (read + 1 < L.code.size() && L.code[read].op == Opcode::mov
						&& L.code[read + 1].op == Opcode::mov)
				{
					LirInst fused{};
					fused.loc = L.code[read].loc;
					fused.op = Opcode::mov2;
					fused.u.mov2.dst0 = L.code[read].u.mov.dst;
					fused.u.mov2.src0 = L.code[read].u.mov.src;
					fused.u.mov2.dst1 = L.code[read + 1].u.mov.dst;
					fused.u.mov2.src1 = L.code[read + 1].u.mov.src;
					L.code[write++] = fused;
					++read;
				}
				else
				{
					L.code[write++] = L.code[read];
				}
			}
			L.code.resize(write);

			auto i0_producer_dst = [](const LirInst& prev) -> std::optional<uint16_t>
			{
				static_assert(offsetof(decltype(LirInst::u), mov) == 0);
				static_assert(offsetof(decltype(LirInst::u.mov), dst) == 0);
				static_assert(offsetof(decltype(LirInst::u.ldi), dst) == 0);
				static_assert(offsetof(decltype(LirInst::u.load), dst) == 0);
				static_assert(offsetof(decltype(LirInst::u.arith), dst) == 0);
				static_assert(offsetof(decltype(LirInst::u.arith_imm), dst) == 0);
				static_assert(offsetof(decltype(LirInst::u.field), dst) == 0);
				static_assert(offsetof(decltype(LirInst::u.field_imm), dst) == 0);
				if (!OPCODE_INFO[static_cast<size_t>(prev.op)].writes_i0)
				{
					return std::nullopt;
				}
				return prev.u.mov.dst;
			};
			auto d0_store_dst = [](const LirInst& prev) -> std::optional<uint16_t>
			{
				UnboxedFloatKind kind{unboxed_float_kind(prev.op)};
				if (kind != UnboxedFloatKind::None && kind != UnboxedFloatKind::Comparison
				    && (prev.unboxed_float_mode == UnboxedFloatMode::StoreLeft
				        || prev.unboxed_float_mode == UnboxedFloatMode::StoreRight
				        || prev.unboxed_float_mode == UnboxedFloatMode::StoreImm))
				{
					return prev.u.arith.dst;
				}
				return std::nullopt;
			};
			for (size_t idx = 1; idx < L.code.size(); ++idx)
			{
				const LirInst& prev{L.code[idx - 1]};
				LirInst& curr{L.code[idx]};
				if (curr.op == Opcode::ldk)
				{
					if (auto d0_dst = d0_store_dst(prev); d0_dst && *d0_dst == curr.u.field.key)
					{
						curr.op = Opcode::ldkd0;
					}
					else if (auto prev_dst = i0_producer_dst(prev))
					{
						if (*prev_dst == curr.u.field.key)
						{
							curr.op = Opcode::ldk0;
						}
						else if (*prev_dst == curr.u.field.obj)
						{
							curr.op = Opcode::ldko0;
						}
					}
				}
				else if (curr.op == Opcode::stk)
				{
					if (auto prev_dst = i0_producer_dst(prev))
					{
						if (*prev_dst == curr.u.field.val)
						{
							curr.op = Opcode::stkv0;
						}
						else if (*prev_dst == curr.u.field.obj)
						{
							curr.op = Opcode::stko0;
						}
					}
				}
				else if (curr.op == Opcode::ldki)
				{
					if (auto prev_dst = i0_producer_dst(prev); prev_dst && *prev_dst == curr.u.field_imm.obj)
					{
						curr.op = Opcode::ldkio0;
					}
				}
				else if (curr.op == Opcode::stki)
				{
					if (auto d0_dst = d0_store_dst(prev); d0_dst && *d0_dst == curr.u.field_imm.val)
					{
						curr.op = Opcode::stkivd0;
					}
				}
				else if (curr.op == Opcode::add)
				{
					if (auto prev_dst = i0_producer_dst(prev); prev_dst && *prev_dst == curr.u.arith.rhs)
					{
						curr.op = Opcode::add0;
					}
				}
				else if (curr.op == Opcode::mul)
				{
					if (auto prev_dst = i0_producer_dst(prev); prev_dst && *prev_dst == curr.u.arith.rhs)
					{
						curr.op = Opcode::mul0;
					}
				}
				else if (curr.op == Opcode::bn)
				{
					if (auto prev_dst = i0_producer_dst(prev); prev_dst && *prev_dst == curr.u.label.src)
					{
						curr.op = Opcode::bn0;
					}
				}
				else if (unboxed_float_kind(curr.op) != UnboxedFloatKind::None
				         && (curr.unboxed_float_mode == UnboxedFloatMode::Start
				             || curr.unboxed_float_mode == UnboxedFloatMode::StartImm))
				{
					if (auto prev_dst = i0_producer_dst(prev); prev_dst && *prev_dst == curr.u.arith.lhs)
					{
						curr.unboxed_float_mode = curr.unboxed_float_mode == UnboxedFloatMode::Start
						                          ? UnboxedFloatMode::StartI0
						                          : UnboxedFloatMode::StartI0Imm;
					}
				}
			}

			std::unordered_map<uint32_t, size_t> label_pos;
			size_t off = 0;
			int last_line = 0;
			uint32_t last_file = 0;
			for (LirInst& i : L.code)
			{
				if (i.op == Opcode::loc)
				{
					label_pos[i.u.label.id] = off;
				}
				else
				{
					if (i.loc.line != 0 && (i.loc.line != last_line || i.loc.file_id != last_file))
					{
						last_line = i.loc.line;
						last_file = i.loc.file_id;
						lines.push_back({static_cast<uint32_t>(off), static_cast<uint32_t>(i.loc.line),
														 last_file});
					}
					off += encoded_words(i);
				}
			}

			std::vector<Code> bc;
			bc.reserve(off);
			for (LirInst& i : L.code)
			{
				emit_inst(bc, L, i, label_pos);
			}
			return bc;
		}

		void emit_inst(std::vector<Code>& bc, LirLambda& L, LirInst& i,
									 std::unordered_map<uint32_t, size_t>& label_pos)
		{
			auto&& emit_load = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{i.u.load.dst, i.u.load.idx};
				emit_operand(bc, op);
			};
			auto&& emit_store = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{i.u.store.idx, i.u.store.src};
				emit_operand(bc, op);
			};
			auto&& emit_direct_call = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{i.u.call.width, i.u.call.callee, i.u.call.nargs};
				emit_operand(bc, op);
			};
			auto&& emit_control = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{i.u.call.width};
				emit_operand(bc, op);
			};
			auto&& emit_unary = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{i.u.arith.dst, i.u.arith.lhs};
				emit_operand(bc, op);
			};
			auto&& emit_binary = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{i.u.arith.dst, i.u.arith.lhs, i.u.arith.rhs};
				emit_operand(bc, op);
			};
			auto&& emit_binary_imm = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{i.u.arith.dst, i.u.arith.lhs, i.u.arith_imm.imm};
				emit_operand(bc, op);
			};
			auto&& emit_comparison = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{};
				op.a = i.u.if_cmp.lhs;
				op.b = i.u.if_cmp.rhs;
				op.size = narrow_or_die<uint32_t>(db, i.loc,
					label_target(i.loc, label_pos, i.u.if_cmp.id) - (bc.size() + op_words<Instr>()));
				emit_operand(bc, op);
			};
			auto&& emit_comparison_imm = [&]<typename Instr>()
			{
				emit_opcode(bc, i.op);
				Instr op{};
				op.a = i.u.if_cmp_imm.lhs;
				op.size = narrow_or_die<uint32_t>(db, i.loc,
					label_target(i.loc, label_pos, i.u.if_cmp_imm.id) - (bc.size() + op_words<Instr>()));
				op.imm = i.u.if_cmp_imm.imm;
				emit_operand(bc, op);
			};
			auto&& emit_call_slot = [&]<typename Instr>(size_t& counter)
			{
				emit_replicated(bc, i.op, counter);
				Instr op{};
				op.w = i.u.call.width;
				op.upvalue_idx = i.u.call.upvalue_idx;
				op.nargs = i.u.call.nargs;
				emit_operand(bc, op);
			};
			auto&& emit_call_atom = [&]<typename Instr>(size_t& counter)
			{
				emit_replicated(bc, i.op, counter);
				Instr op{};
				op.w = i.u.call.width;
				op.idx = i.u.call.idx;
				op.nargs = i.u.call.nargs;
				emit_operand(bc, op);
			};
			switch (i.op)
			{
				case Opcode::loc:
					break;

				case Opcode::trunc: emit_unary.template operator()<OP_trunc>(); break;
				case Opcode::car: emit_unary.template operator()<OP_car>(); break;
				case Opcode::cdr: emit_unary.template operator()<OP_cdr>(); break;
				case Opcode::sqrt: emit_unary.template operator()<OP_sqrt>(); break;
				case Opcode::sqr: emit_unary.template operator()<OP_sqr>(); break;
				case Opcode::floor: emit_unary.template operator()<OP_floor>(); break;
				case Opcode::round: emit_unary.template operator()<OP_round>(); break;
				case Opcode::ceil: emit_unary.template operator()<OP_ceil>(); break;

				case Opcode::mov:
				{
					emit_opcode(bc, Opcode::mov);
					OP_mov op{};
					op.dst = i.u.mov.dst;
					op.src = i.u.mov.src;
					emit_operand(bc, op);
					break;
				}

				case Opcode::mov2:
				{
					emit_opcode(bc, Opcode::mov2);
					OP_mov2 op{};
					op.dst0 = i.u.mov2.dst0;
					op.src0 = i.u.mov2.src0;
					op.dst1 = i.u.mov2.dst1;
					op.src1 = i.u.mov2.src1;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldi:
				{
					emit_opcode(bc, Opcode::ldi);
					OP_ldi op{};
					op.dst = i.u.ldi.dst;
					op.imm = i.u.ldi.imm;
					emit_operand(bc, op);
					break;
				}
				case Opcode::ldc: emit_load.template operator()<OP_ldc>(); break;
				case Opcode::ldcb: emit_load.template operator()<OP_ldcb>(); break;
				case Opcode::ldb: emit_load.template operator()<OP_ldb>(); break;
				case Opcode::stcb: emit_store.template operator()<OP_stcb>(); break;
				case Opcode::stb: emit_store.template operator()<OP_stb>(); break;

				case Opcode::box:
				{
					emit_opcode(bc, Opcode::box);
					OP_box op{};
					op.reg = i.u.box.reg;
					emit_operand(bc, op);
					break;
				}

				case Opcode::clo:
				{
					emit_opcode(bc, Opcode::clo);
					OP_clo op{};
					op.dst = i.u.closure.dst;
					op.n_captures = i.u.closure.n_captures;
					op.tmpl = pool_ref_bits(i.u.closure.pool_idx);
					emit_operand(bc, op);
					if (i.u.closure.n_captures > 0)
					{
						size_t at = bc.size();
						bc.resize(at + clo_capture_words(i.u.closure.n_captures), 0);
						std::memcpy(
							bc.data() + at,
							L.captures.data() + static_cast<size_t>(i.u.closure.first_capture),
							static_cast<size_t>(i.u.closure.n_captures) * sizeof(OP_make_closure_capture));
					}
					break;
				}

				case Opcode::add: emit_binary.template operator()<OP_add>(); break;
				case Opcode::add0:
				{
					emit_opcode(bc, Opcode::add0);
					OP_add0 op{i.u.arith.dst, i.u.arith.lhs};
					emit_operand(bc, op);
					break;
				}
				case Opcode::sub: emit_binary.template operator()<OP_sub>(); break;
				case Opcode::mul: emit_binary.template operator()<OP_mul>(); break;
				case Opcode::mul0:
				{
					emit_opcode(bc, Opcode::mul0);
					OP_mul0 op{i.u.arith.dst, i.u.arith.lhs};
					emit_operand(bc, op);
					break;
				}
				case Opcode::div: emit_binary.template operator()<OP_div>(); break;
				case Opcode::ash: emit_binary.template operator()<OP_ash>(); break;
				case Opcode::band: emit_binary.template operator()<OP_band>(); break;
				case Opcode::min: emit_binary.template operator()<OP_min>(); break;
				case Opcode::max: emit_binary.template operator()<OP_max>(); break;
				case Opcode::cmp: emit_binary.template operator()<OP_cmp>(); break;
				case Opcode::eq: emit_binary.template operator()<OP_eq>(); break;
				case Opcode::lt: emit_binary.template operator()<OP_lt>(); break;
				case Opcode::le: emit_binary.template operator()<OP_le>(); break;
				case Opcode::gt: emit_binary.template operator()<OP_gt>(); break;
				case Opcode::ge: emit_binary.template operator()<OP_ge>(); break;
				case Opcode::addi: emit_binary_imm.template operator()<OP_addi>(); break;
				case Opcode::subi: emit_binary_imm.template operator()<OP_subi>(); break;
				case Opcode::muli: emit_binary_imm.template operator()<OP_muli>(); break;
				case Opcode::divi: emit_binary_imm.template operator()<OP_divi>(); break;
				case Opcode::ashi: emit_binary_imm.template operator()<OP_ashi>(); break;
				case Opcode::bandi: emit_binary_imm.template operator()<OP_bandi>(); break;
				case Opcode::mini: emit_binary_imm.template operator()<OP_mini>(); break;
				case Opcode::maxi: emit_binary_imm.template operator()<OP_maxi>(); break;
				case Opcode::cmpi: emit_binary_imm.template operator()<OP_cmpi>(); break;
				case Opcode::eqi: emit_binary_imm.template operator()<OP_eqi>(); break;
				case Opcode::lti: emit_binary_imm.template operator()<OP_lti>(); break;
				case Opcode::lei: emit_binary_imm.template operator()<OP_lei>(); break;
				case Opcode::gti: emit_binary_imm.template operator()<OP_gti>(); break;
				case Opcode::gei: emit_binary_imm.template operator()<OP_gei>(); break;

				case Opcode::addf:
				case Opcode::subf:
				case Opcode::mulf:
				case Opcode::divf:
				case Opcode::ashf:
				case Opcode::bandf:
				case Opcode::minf:
				case Opcode::maxf:
				case Opcode::truncf:
				case Opcode::sqrtf:
				case Opcode::sqrf:
				case Opcode::floorf:
				case Opcode::roundf:
				case Opcode::ceilf:
				case Opcode::cmpf:
				case Opcode::ltf:
				case Opcode::lef:
				case Opcode::gtf:
				case Opcode::gef:
				{
					emit_opcode(bc, i.op);
					JETC_DIE_UNLESS(db, i.loc, unboxed_float_valid(i.op, i.unboxed_float_mode),
												 "codegen: invalid unboxed float instruction");
					uint64_t rhs = i.unboxed_float_mode == UnboxedFloatMode::StartImm
					               || i.unboxed_float_mode == UnboxedFloatMode::StartI0Imm
					               || i.unboxed_float_mode == UnboxedFloatMode::Imm
					               || i.unboxed_float_mode == UnboxedFloatMode::StoreImm
					               ? i.u.arith_imm.imm
					               : i.u.arith.rhs;
					OP_unboxed_float operands{.dst = i.u.arith.dst, .a = i.u.arith.lhs, .mode = i.unboxed_float_mode, .b = rhs};
					emit_operand(bc, operands);
					break;
				}

				case Opcode::bn:
				{
					emit_opcode(bc, Opcode::bn);
					OP_bn op{};
					op.src = i.u.label.src;
					op.size = narrow_or_die<uint32_t>(db, i.loc,
						label_target(i.loc, label_pos, i.u.label.id) - (bc.size() + op_words<OP_bn>()));
					emit_operand(bc, op);
					break;
				}

				case Opcode::bn0:
				{
					emit_opcode(bc, Opcode::bn0);
					OP_bn0 op{};
					op.size = narrow_or_die<uint32_t>(db, i.loc,
						label_target(i.loc, label_pos, i.u.label.id) - (bc.size() + op_words<OP_bn0>()));
					emit_operand(bc, op);
					break;
				}

				case Opcode::bcmp: emit_comparison.template operator()<OP_bcmp>(); break;
				case Opcode::beq: emit_comparison.template operator()<OP_beq>(); break;
				case Opcode::blt: emit_comparison.template operator()<OP_blt>(); break;
				case Opcode::ble: emit_comparison.template operator()<OP_ble>(); break;
				case Opcode::bgt: emit_comparison.template operator()<OP_bgt>(); break;
				case Opcode::bge: emit_comparison.template operator()<OP_bge>(); break;
				case Opcode::bcmpi: emit_comparison_imm.template operator()<OP_bcmpi>(); break;
				case Opcode::beqi: emit_comparison_imm.template operator()<OP_beqi>(); break;
				case Opcode::blti: emit_comparison_imm.template operator()<OP_blti>(); break;
				case Opcode::blei: emit_comparison_imm.template operator()<OP_blei>(); break;
				case Opcode::bgti: emit_comparison_imm.template operator()<OP_bgti>(); break;
				case Opcode::bgei: emit_comparison_imm.template operator()<OP_bgei>(); break;

				case Opcode::skp:
				{
					emit_opcode(bc, Opcode::skp);
					OP_skp op{};
					op.size = narrow_or_die<uint32_t>(db, i.loc,
						label_target(i.loc, label_pos, i.u.label.id) - (bc.size() + op_words<OP_skp>()));
					emit_operand(bc, op);
					break;
				}

				case Opcode::ret:
				{
					emit_opcode(bc, Opcode::ret);
					OP_ret op{};
					op.src = i.u.ret.src;
					emit_operand(bc, op);
					break;
				}

				case Opcode::c: emit_direct_call.template operator()<OP_c>(); break;
				case Opcode::ct: emit_direct_call.template operator()<OP_ct>(); break;

				case Opcode::cst:
				{
					emit_opcode(bc, Opcode::cst);
					OP_cst op{};
					op.w = i.u.call.width;
					op.nargs = i.u.call.nargs;
					emit_operand(bc, op);
					break;
				}

				case Opcode::app:
				{
					emit_opcode(bc, Opcode::app);
					OP_app op{};
					op.w = i.u.call.width;
					emit_operand(bc, op);
					break;
				}

				case Opcode::rst: emit_control.template operator()<OP_rst>(); break;
				case Opcode::coro: emit_control.template operator()<OP_coro>(); break;

				case Opcode::itn1:
				{
					emit_opcode(bc, i.op);
					OP_itn1 op{};
					op.cursor = i.u.iter.cursor;
					op.dst = i.u.iter.dst0;
					op.size = narrow_or_die<uint32_t>(db, i.loc,
						label_target(i.loc, label_pos, i.u.iter.id) - (bc.size() + op_words<OP_itn1>()));
					emit_operand(bc, op);
					break;
				}

				case Opcode::itn2:
				{
					emit_opcode(bc, i.op);
					OP_itn2 op{};
					op.cursor = i.u.iter.cursor;
					op.dst0 = i.u.iter.dst0;
					op.dst1 = i.u.iter.dst1;
					op.size = narrow_or_die<uint32_t>(db, i.loc,
						label_target(i.loc, label_pos, i.u.iter.id) - (bc.size() + op_words<OP_itn2>()));
					emit_operand(bc, op);
					break;
				}

				case Opcode::ccb0:
					emit_call_slot.template operator()<OP_ccb>(v_cus);
					break;
				case Opcode::ccbt0:
					emit_call_slot.template operator()<OP_ccbt>(v_cust);
					break;
				case Opcode::cl0:
					emit_call_atom.template operator()<OP_cl>(v_cl);
					break;
				case Opcode::clt0:
					emit_call_atom.template operator()<OP_clt>(v_clt);
					break;
				case Opcode::cc0:
					emit_call_atom.template operator()<OP_cc>(v_cu);
					break;
				case Opcode::cct0:
					emit_call_atom.template operator()<OP_cct>(v_cut);
					break;

				case Opcode::cs0:
				{
					emit_replicated(bc, i.op, v_cself);
					OP_cs op{};
					op.w = i.u.call.width;
					op.nargs = i.u.call.nargs;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldk:
				{
					emit_opcode(bc, Opcode::ldk);
					OP_ldk op{};
					op.dst = i.u.field.dst;
					op.obj = i.u.field.obj;
					op.key = i.u.field.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldk0:
				{
					emit_opcode(bc, Opcode::ldk0);
					OP_ldk0 op{};
					op.dst = i.u.field.dst;
					op.obj = i.u.field.obj;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldkd0:
				{
					emit_opcode(bc, Opcode::ldkd0);
					OP_ldkd0 op{};
					op.dst = i.u.field.dst;
					op.obj = i.u.field.obj;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldko0:
				{
					emit_opcode(bc, Opcode::ldko0);
					OP_ldko0 op{};
					op.dst = i.u.field.dst;
					op.key = i.u.field.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::stk:
				{
					emit_opcode(bc, Opcode::stk);
					OP_stk op{};
					op.obj = i.u.field.obj;
					op.key = i.u.field.key;
					op.val = i.u.field.val;
					emit_operand(bc, op);
					break;
				}

				case Opcode::stkv0:
				{
					emit_opcode(bc, Opcode::stkv0);
					OP_stkv0 op{};
					op.obj = i.u.field.obj;
					op.key = i.u.field.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::stko0:
				{
					emit_opcode(bc, Opcode::stko0);
					OP_stko0 op{};
					op.key = i.u.field.key;
					op.val = i.u.field.val;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldki:
				{
					emit_opcode(bc, Opcode::ldki);
					OP_ldki op{};
					op.dst = i.u.field_imm.dst;
					op.obj = i.u.field_imm.obj;
					op.key = i.u.field_imm.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldkio0:
				{
					emit_opcode(bc, Opcode::ldkio0);
					OP_ldkio0 op{};
					op.dst = i.u.field_imm.dst;
					op.key = i.u.field_imm.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::stki:
				{
					emit_opcode(bc, Opcode::stki);
					OP_stki op{};
					op.obj = i.u.field_imm.obj;
					op.key = i.u.field_imm.key;
					op.val = i.u.field_imm.val;
					emit_operand(bc, op);
					break;
				}

				case Opcode::stkivd0:
				{
					emit_opcode(bc, Opcode::stkivd0);
					OP_stkivd0 op{};
					op.obj = i.u.field_imm.obj;
					op.key = i.u.field_imm.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldkm:
				{
					emit_opcode(bc, Opcode::ldkm);
					OP_ldkm op{};
					op.dst = i.u.field.dst;
					op.obj = i.u.field.obj;
					op.key = i.u.field.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldkmi:
				{
					emit_opcode(bc, Opcode::ldkmi);
					OP_ldkmi op{};
					op.dst = i.u.field_imm.dst;
					op.obj = i.u.field_imm.obj;
					op.key = i.u.field_imm.key;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldkd:
				{
					emit_opcode(bc, Opcode::ldkd);
					OP_ldkd op{};
					op.dst = i.u.field.dst;
					op.obj = i.u.field.obj;
					op.key = i.u.field.key;
					op.dfl = i.u.field.val;
					emit_operand(bc, op);
					break;
				}

				case Opcode::ldkdi:
				{
					emit_opcode(bc, Opcode::ldkdi);
					OP_ldkdi op{};
					op.dst = i.u.field_imm.dst;
					op.obj = i.u.field_imm.obj;
					op.key = i.u.field_imm.key;
					op.dfl = i.u.field_imm.val;
					emit_operand(bc, op);
					break;
				}

				default:
					JETC_DIE(db, i.loc, "lir emit: unexpected opcode {}", i.op);
			}
		}

		Bytecode emit()
		{
			std::vector<LambdaDebug::Line> toplevel_lines;
			std::vector<Code> toplevel_code = emit_code(prog.lambdas[0], toplevel_lines);
			std::vector<Code> code_section;
			SourceMaps source_maps;
			for (size_t slot = 0; slot < prog.pool.size(); ++slot)
			{
				if (prog.pool_to_lambda[slot] >= 0)
				{
					source_maps.push_back(fill_lambda_entry(static_cast<uint16_t>(slot), code_section));
				}
			}
			while (code_section.size() % 8 != 0)
			{
				code_section.push_back(0);
			}
			uint64_t toplevel_word_off = code_section.size();
			code_section.insert(code_section.end(), toplevel_code.begin(), toplevel_code.end());
			source_maps.push_back(std::move(toplevel_lines));

			// [BytecodeHeader][pool entries][64B-aligned code section][debug section]
			Bytecode out;
			BytecodeHeader header{};
			header.n_toplevel_slots = narrow_or_die<uint32_t>(db, prog.lambdas[0].loc, prog.lambdas[0].frame_regs());
			header.n_constants = narrow_or_die<uint32_t>(db, prog.lambdas[0].loc, prog.pool.size());
			header.code_words = code_section.size();
			header.toplevel_word_off = toplevel_word_off;
			header.toplevel_words = toplevel_code.size();
			emit_raw(out, &header, sizeof(header));
			for (std::string& entry : prog.pool)
			{
				out.insert(out.end(), entry.begin(), entry.end());
			}
			emit_raw(out, code_section.data(), code_section.size() * sizeof(Code));
			header.debug_offset = out.size();
			std::memcpy(out.data(), &header, sizeof(header));
			debug_section(source_maps, out);
			return out;
		}
	};

}

Bytecode Compiler::compile()
{
	Program& program = ast();

	LirProgram lir;
	LirEmitter emitter{*this, lir};
	emitter.emit_program(program);

	return BytecodeEmitter{*this, lir}.emit();
}

Bytecode compile(std::string source, std::string filename, CompileFlags flags, std::string_view prelude)
{
	Compiler compiler;
	compiler.source = std::move(source);
	compiler.filename = std::move(filename);
	compiler.prelude = prelude;
	compiler.flags_ = flags;
	return compiler.compile();
}

namespace
{

	Atom datum_to_atom(VmState& vm, Expr* expr)
	{
		switch (expr->kind)
		{
			case ExprKind::NumberLit:
			{
				double val = number_lit_value(expr->number_lit.text);
				return box(Number::from_ieee(val));
			}
			case ExprKind::StringLit:
				return vm.gc.alloc_tagged<String>(vm, expr->string_lit.value);
			case ExprKind::BooleanLit:
				return box(expr->boolean_lit.value);
			case ExprKind::CharacterLit:
				return box(static_cast<Character>(expr->character_lit.value));
			case ExprKind::SymbolLit:
				return box(vm.symbols.intern(expr->symbol_lit.name));
			case ExprKind::Call:
			{
				Expr* proc = expr->call.proc;
				JET_DIE_UNLESS(&vm, proc->kind == ExprKind::VarRef, "datum_to_atom: bad call proc");
				std::string_view name = proc->var_ref.name;
				if (name == "list")
				{
					Atom result = box(EmptyList{});
					for (size_t i = expr->call.args.size(); i-- > 0;)
					{
						result = cons(vm, datum_to_atom(vm, expr->call.args[i]), result);
					}
					return result;
				}
				if (name == "cons")
				{
					JET_DIE_UNLESS(&vm, expr->call.args.size() == 2, "datum_to_atom: cons arity");
					return cons(
						vm,
						datum_to_atom(vm, expr->call.args[0]),
						datum_to_atom(vm, expr->call.args[1]));
				}
				if (name == "vector")
				{
					Vec values;
					for (uint32_t i = 0; i < expr->call.args.size(); ++i)
					{
						values.push_back(datum_to_atom(vm, expr->call.args[i]));
					}
					return vm.gc.alloc_tagged<Vec>(vm, std::move(values));
				}
				if (name == "bytevector")
				{
					ByteVector bv;
					bv.reserve(expr->call.args.size());
					for (uint32_t i = 0; i < expr->call.args.size(); ++i)
					{
						Atom val = datum_to_atom(vm, expr->call.args[i]);
						bv.push_back(as_uint8_or_die(vm, val));
					}
					return vm.gc.alloc_tagged<ByteVector>(vm, std::move(bv));
				}
				if (is_struct_constructor(name))
				{
					Atom* bound_type = vm.env.lookup(name);
					JET_DIE_UNLESS(
						&vm,
						bound_type,
						"read: '{}' is unbound",
						name
						);
					std::vector<Atom> args;
					args.reserve(expr->call.args.size());
					for (uint32_t i = 0; i < expr->call.args.size(); ++i)
					{
						args.push_back(datum_to_atom(vm, expr->call.args[i]));
					}
					return construct_struct(vm, unbox<StructType>(*bound_type), args.data(),
																	args.data() + args.size());
				}
				JET_DIE(&vm, "datum_to_atom: unexpected call proc");
			}
			default:
				JET_DIE(&vm, "datum_to_atom: unexpected ExprKind {}", expr->kind);
		}
	}

	Atom read_port(VmState& vm, Atom p)
	{
		Compiler db;
		db.file_table.push_back("<read>");
		Port* base = slow_unbox<Port>(vm, p);
		JET_DIE_UNLESS(&vm, base->is_input(), "read: not an input port");
		IPort* port = static_cast<IPort*>(base);
		LexState lex{port, db, 0};
		lex.read_mode = true;
		ParseState parser{
			.tokens = {},
			.stream_lex = &lex,
			.la_ = {},
			.current_ = {},
			.db = db,
		};
		if (parser.at_end())
		{
			return make_eof();
		}
		Expr* datum = parser.parse_datum();
		return datum_to_atom(vm, datum);
	}

}

void init_reader(VmState& vm)
{
	Env& environment = vm.env;
	environment.bind("read", make_prim<read_port>(vm));
}
