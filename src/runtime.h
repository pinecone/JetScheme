// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#pragma once

#include "atom.h"
#include "error.h"
#include "numbers.h"
#include "platform.h"
#include "vm.h"

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct Cons
{
	Cons(Atom car_value, Atom cdr_value)
		: car{car_value}, cdr{cdr_value}
	{
	}

	mutable Atom car, cdr;
};

bool operator==(Cons& first, Cons& second);

JET_ALWAYS_INLINE inline Atom cons(VmState& s, Atom obj1, Atom obj2)
{
	return s.gc.alloc_tagged<Cons>(s, obj1, obj2);
}

inline Atom car(VmState& s, Atom a)
{
	return slow_unbox<Cons>(s, a)->car;
}

inline Atom cdr(VmState& s, Atom a)
{
	return slow_unbox<Cons>(s, a)->cdr;
}

Atom is_list(VmState& s, Atom a);

void init_lists(VmState& s);

template <typename Out>
Out list_to_args(VmState& s, Atom list, Out out)
{
	for (Atom x = list; !is_type<jet::Type::EmptyList>(x); x = cdr(s, x))
	{
		*out++ = car(s, x);
	}
	return out;
}

inline const std::string& symbol_to_string(Symbol symbol) { return *symbol; }
Atom string_to_symbol(VmState& s, Atom a);

void init_symbols(VmState& s);

bool operator==(Vec& v1, Vec& v2);

Atom vector_ctor(VmState& s, Atom* first, Atom* last);
Atom make_vector(VmState& s, Atom n, Atom f);
Atom vector_ref(VmState& s, Atom v, Atom i);
Atom vector_length(VmState& s, Atom v);
void init_vecs(VmState& s);

Atom string_ref(VmState& s, Atom str, Atom k);

Atom bytevector_u8_ref(VmState& s, Atom bv, Atom k);
void init_bytevectors(VmState& s);

struct EqualContext;
struct Struct;
class StructType;
using EqualRecur = bool (*)(EqualContext&, Atom, Atom);

enum class StructKind : uint8_t
{
	Scheme,
	Tuple,
	HashSet,
	HashMap,
	Cursor,
	Escape,
	Coro,
	Yield,
};

struct StructOps
{
	StructKind kind;
	VmOp constructor;
	ObjShape shape;
	StructDestructor destroy;
	bool (*equal)(EqualContext&, Struct*, Struct*, EqualRecur);
	void (*display)(VmState&, Struct*, std::string&);
	void (*write)(VmState&, Struct*, std::string&);
};

class StructType
{
public:
	StructType(VmState& s, Atom name, std::vector<Atom> field_names, Arity arity, const StructOps& ops)
		: name_{name},
			field_names_{std::move(field_names)},
			arity_{arity},
			destructor_id_{s.gc.register_struct_destructor(s, ops.destroy)},
			kind_{ops.kind},
			ops_{&ops}
	{
	}

	Atom name() const { return name_; }
	Arity arity() const { return arity_; }
	uint16_t destructor_id() const { return destructor_id_; }
	StructKind kind() const { return kind_; }
	const StructOps& ops() const { return *ops_; }

	int find(Atom key) const
	{
		for (size_t i = 0; i < field_names_.size(); ++i)
		{
			if (field_names_[i].bits == key.bits)
			{
				return static_cast<int>(i);
			}
		}
		return -1;
	}

private:
	Atom name_;
	std::vector<Atom> field_names_;
	Arity arity_;
	uint16_t destructor_id_;
	StructKind kind_;
	const StructOps* ops_;
};

inline Atom make_struct_type(VmState& s, Atom name, std::vector<Atom> field_names, Arity arity,
                             const StructOps& ops)
{
	return s.gc.alloc_tagged<StructType>(s, s, name, std::move(field_names), arity, ops);
}

inline bool operator==(StructType& a, StructType& b)
{
	return &a == &b;
}

struct Struct
{
	StructType* type;

	explicit Struct(StructType* type_) : type{type_} {}

	Struct(const Struct&) = delete;
	Struct& operator=(const Struct&) = delete;
};

struct Escape : Struct
{
	inline static Atom type_atom{};

	Code* resume_pc;
	// The coroutine whose stack holds the `let/ec` frame.
	Coro* owner;
	uint64_t host_token;
	uint32_t n_frames;
	uint16_t dst;

	// One instruction, [handler][tag][Escape*], installed as the return address of
	// frame n_frames - 1 for exactly as long as the extent lives.
	Code retk_code[OPCODE_WORDS + op_words<OP_retx>()];

	Escape(StructType* type_, Code* resume_pc_, Coro* owner_, uint64_t host_token_, uint32_t n_frames_,
	       uint16_t dst_)
		: Struct{type_}, resume_pc{resume_pc_}, owner{owner_}, host_token{host_token_}, n_frames{n_frames_},
	dst{dst_}, retk_code{} {}
};

void init_escapes(VmState& s);

enum class CoroState : uint8_t
{
	Suspended,
	Running,
	Completed,
	Dead,
};

struct Coro : Struct
{
	inline static Atom type_atom{};

	// Holds this coroutine's own stack while suspended and the parent's saved stack
	// while running; `switch_stack` keeps every storage owned by exactly one holder.
	SavedStack stack;
	Code* consequent_pc{};
	uint32_t running_index{};
	uint16_t dst{};
	CoroState state{CoroState::Suspended};

	explicit Coro(StructType* type_) : Struct{type_} {}

	void trace(Gc& gc)
	{
		if (!stack.storage)
		{
			return;
		}
		Atom* frontier = stack.top;
		for (Frame& frame : stack.frames)
		{
			if (stack.base + frame.top > frontier)
			{
				frontier = stack.base + frame.top;
			}
			if (frame.closure)
			{
				gc.mark_atom(Atom::make_tagged(jet_tag::procedure, frame.closure).bits);
			}
		}
		for (Atom* p = stack.base; p < frontier; ++p)
		{
			gc.mark_atom(p->bits);
		}
		// Same stale-slot invariant as `VmState::stack_watermark`: this scan does not
		// reach above the frontier, so that region must be zero before the sweep.
		std::memset(frontier, 0, static_cast<size_t>(stack.watermark - frontier) * sizeof(Atom));
		stack.watermark = frontier;
	}
};

struct Yield : Struct
{
	inline static Atom type_atom{};

	Struct* target;

	Yield(StructType* type_, Struct* target_) : Struct{type_}, target{target_} {}

	void trace(Gc& gc) { gc.mark_atom(Atom::make_tagged(jet_tag::struct_, target).bits); }
};

void init_coroutines(VmState& s);

struct CursorOps
{
	VmOp next1;
	VmOp next2;
};

struct Cursor : Struct
{
	Atom target;
	const CursorOps* ops;

	Cursor(StructType* type, Atom target_, const CursorOps* ops_) : Struct{type}, target{target_},
	ops{ops_} {}

	void trace(Gc& gc) { gc.mark_atom(target.bits); }
};

struct VectorCursor : Cursor
{
	inline static Atom type_atom{};
	Vec* vector;
	size_t slot;

	VectorCursor(StructType* type, Atom target, const CursorOps* ops)
		: Cursor{type, target, ops}, vector{unbox<Vec>(target)}, slot{vector->cursors.size()}
	{
		vector->cursors.push_back(this);
		vector->cursor_indices.push_back(0);
	}

	~VectorCursor() {
		detach();
	}

	void detach()
	{
		if (!vector)
		{
			return;
		}
		VectorCursor* moved = vector->cursors.back();
		vector->cursors[slot] = moved;
		vector->cursor_indices[slot] = vector->cursor_indices.back();
		moved->slot = slot;
		vector->cursors.pop_back();
		vector->cursor_indices.pop_back();
		vector = nullptr;
	}
};

inline Vec::~Vec()
{
	for (VectorCursor* cursor : cursors)
	{
		cursor->vector = nullptr;
	}
}

struct SchemeStruct : Struct
{
	uint32_t n_fields;
	Atom values[];

	SchemeStruct(StructType* type, uint32_t n) : Struct{type}, n_fields{n} {}

	static SchemeStruct* alloc(VmState& s, StructType* type, uint32_t n_fields)
	{
		size_t total = sizeof(SchemeStruct) + static_cast<size_t>(n_fields) * sizeof(Atom);
		void* mem = s.gc.alloc(s, total, jet_tag::struct_, type->destructor_id());
		return new (mem) SchemeStruct{type, n_fields};
	}

	void trace(Gc& gc)
	{
		for (uint32_t i = 0; i < n_fields; ++i)
		{
			gc.mark_atom(values[i].bits);
		}
	}

	SchemeStruct(const SchemeStruct&) = delete;
	SchemeStruct& operator=(const SchemeStruct&) = delete;
};

struct Tuple : Struct
{
	static constexpr uint32_t hash_unset = 0;
	static constexpr uint32_t hash_illegal = 1;

	uint32_t size;
	uint32_t hash;
	Atom elements[];

	Tuple(StructType* type, uint32_t size_) : Struct{type}, size{size_}, hash{hash_unset} {}

	static Tuple* alloc(VmState& s, StructType* type, uint32_t size)
	{
		size_t total = sizeof(Tuple) + static_cast<size_t>(size) * sizeof(Atom);
		void* mem = s.gc.alloc(s, total, jet_tag::struct_, type->destructor_id());
		return new (mem) Tuple{type, size};
	}

	void trace(Gc& gc)
	{
		for (uint32_t i = 0; i < size; ++i)
		{
			gc.mark_atom(elements[i].bits);
		}
	}

	Tuple(const Tuple&) = delete;
	Tuple& operator=(const Tuple&) = delete;
};

static_assert(sizeof(Tuple) == 16);

bool is_eqv(VmState& s, Atom a, Atom b);

// Capture-free lambdas share one pool template, so identity would expose optimization choices.
inline bool is_eq(Atom a, Atom b)
{
	return a.bits == b.bits && !is_type<jet::Type::Procedure>(a);
}

// Hashing a value and proving it a legal key are one walk, so the verdict travels with the key.
struct TableKey
{
	Atom atom;
	uint64_t hash;
};

struct HashMapEntry
{
	TableKey key;
	Atom value;
};

enum class FastKeyKind : uint8_t
{
	Bits,
	Tuple,
};

struct FastKey
{
	TableKey key;
	FastKeyKind kind;
};

struct KeyHash
{
	using is_avalanching = void;
	using is_transparent = void;
	size_t operator()(const TableKey& key) const { return key.hash; }
	size_t operator()(const FastKey& key) const { return key.key.hash; }
};

bool equal_key(VmState& vm, const TableKey& first, const TableKey& second);

struct KeyEqual
{
	using is_transparent = void;

	VmState& vm;

	explicit KeyEqual(VmState& vm_) : vm{vm_} {}
	bool operator()(const TableKey& first, const TableKey& second) const
	{
		return equal_key(vm, first, second);
	}
	bool operator()(const FastKey& first, const TableKey& second) const
	{
		if (first.key.hash != second.hash)
		{
			return false;
		}
		if (first.key.atom.bits == second.atom.bits)
		{
			return true;
		}
		if (first.kind == FastKeyKind::Tuple)
		{
			return equal_key(vm, first.key, second);
		}
		return false;
	}
};

template <typename T>
struct GcAllocator
{
	using value_type = T;
	using is_always_equal = std::true_type;

	VmState* vm;

	GcAllocator() = delete;
	explicit GcAllocator(VmState& s) : vm{&s} {}
	template <typename U>
	GcAllocator(const GcAllocator<U>& other) : vm{other.vm} {}

	[[nodiscard]] T* allocate(size_t n)
	{
		static_assert(alignof(T) <= Gc::CELL_SIZE);
		return static_cast<T*>(vm->gc.alloc_raw(*vm, n * sizeof(T)));
	}

	void deallocate(T* p, size_t n)
	{
		vm->gc.free_raw(p, n * sizeof(T));
	}
};

template <typename T, typename U>
bool operator==(const GcAllocator<T>&, const GcAllocator<U>&)
{
	return true;
}

template <typename T, typename U>
bool operator!=(const GcAllocator<T>&, const GcAllocator<U>&)
{
	return false;
}

using TableIndexAllocator = GcAllocator<std::pair<TableKey, size_t>>;
using TableIndex = ankerl::unordered_dense::map<TableKey, size_t, KeyHash, KeyEqual, TableIndexAllocator>;

template <typename T, typename Allocator>
class Ring
{
static_assert(std::is_trivially_copyable_v<T>);

public:
	explicit Ring(const Allocator& allocator) : allocator_{allocator} {}
	~Ring()
	{
		if (values_)
		{
			std::allocator_traits<Allocator>::deallocate(allocator_, values_, mask_ + 1);
		}
	}

	bool empty() const { return count_ == 0; }
	size_t size() const { return count_; }
	T& operator[](size_t index) { return values_[physical(index)]; }
	const T& operator[](size_t index) const { return values_[physical(index)]; }

	void push_back(T value)
	{
		if (!values_ || count_ > mask_)
		{
			grow();
		}
		values_[physical(count_)] = std::move(value);
		++count_;
	}

	void pop_front()
	{
		head_ = (head_ + 1) & mask_;
		--count_;
	}

	void pop_back()
	{
		--count_;
	}

	void clear()
	{
		head_ = 0;
		count_ = 0;
	}

private:
	static constexpr size_t initial_capacity = 4;
	[[no_unique_address]] Allocator allocator_;
	T* values_{};
	size_t mask_{};
	size_t head_{};
	size_t count_{};

	size_t physical(size_t index) const { return (head_ + index) & mask_; }

	void grow()
	{
		size_t old_capacity = values_ ? mask_ + 1 : 0;
		size_t capacity = old_capacity ? old_capacity * 2 : initial_capacity;
		T* values = std::allocator_traits<Allocator>::allocate(allocator_, capacity);
		for (size_t i = 0; i < count_; ++i)
		{
			values[i] = std::move((*this)[i]);
		}
		if (values_)
		{
			std::allocator_traits<Allocator>::deallocate(allocator_, values_, old_capacity);
		}
		values_ = values;
		mask_ = capacity - 1;
		head_ = 0;
	}
};

inline const TableKey& table_entry_key(const TableKey& entry)
{
	return entry;
}

inline const TableKey& table_entry_key(const HashMapEntry& entry)
{
	return entry.key;
}

inline void trace_table_entry(Gc& gc, const TableKey& entry)
{
	gc.mark_atom(entry.atom.bits);
}

inline void trace_table_entry(Gc& gc, const HashMapEntry& entry)
{
	gc.mark_atom(entry.key.atom.bits);
	gc.mark_atom(entry.value.bits);
}

template <typename Entry>
struct TableCursor;

template <typename Entry>
struct Table : Struct
{
	using CursorType = TableCursor<Entry>;

	TableIndex index;
	Ring<Entry, GcAllocator<Entry>> entries;
	Ring<uint64_t, GcAllocator<uint64_t>> live_words;
	std::vector<CursorType*, GcAllocator<CursorType*>> cursors;
	std::vector<size_t, GcAllocator<size_t>> cursor_positions;
	size_t first{};
	size_t last{};

	Table(VmState& s, StructType* type)
		: Struct{type}, index{0, KeyHash{}, KeyEqual{s}, GcAllocator<std::pair<TableKey, size_t>>{s}},
	entries{GcAllocator<Entry>{s}},
	live_words{GcAllocator<uint64_t>{s}}, cursors{GcAllocator<CursorType*>{s}},
	cursor_positions{GcAllocator<size_t>{s}}
	{
	}
	~Table();

	static Table* alloc(VmState& s, StructType* type)
	{
		void* mem = s.gc.alloc(s, sizeof(Table), jet_tag::struct_, type->destructor_id());
		return new (mem) Table{s, type};
	}

	Entry& entry(size_t position) { return entries[position - first]; }
	const Entry& entry(size_t position) const { return entries[position - first]; }

	std::pair<size_t, bool> try_insert(Entry entry)
	{
		size_t position = last;
		auto [it, inserted] = index.try_emplace(table_entry_key(entry), position);
		if (!inserted)
		{
			return {it->second, false};
		}
		size_t word = position / 64;
		if (word == first / 64 + live_words.size())
		{
			live_words.push_back(0);
		}
		entries.push_back(entry);
		set_bit(&live_words[word - first / 64], position % 64);
		++last;
		return {position, true};
	}

	void erase(const TableKey& key)
	{
		auto it = index.find(key);
		if (it == index.end())
		{
			return;
		}
		size_t position = it->second;
		index.erase(it);
		clear_bit(&live_words[position / 64 - first / 64], position % 64);
		entry(position) = {};
		trim();
	}

	bool is_live(size_t position) const
	{
		size_t word = position / 64;
		return test_bit(&live_words[word - first / 64], position % 64);
	}

	size_t next_live(size_t position) const
	{
		position = std::max(position, first);
		if (position >= last)
		{
			return last;
		}
		size_t word = position / 64;
		size_t final_word = (last - 1) / 64;
		uint64_t bits = live_words[word - first / 64] & (~uint64_t{0} << (position % 64));
		while (true)
		{
			if (bits != 0)
			{
				return word * 64 + std::countr_zero(bits);
			}
			if (word == final_word)
			{
				return last;
			}
			++word;
			bits = live_words[word - first / 64];
		}
	}

	void trace(Gc& gc)
	{
		for (size_t position = next_live(first); position < last; position = next_live(position + 1))
		{
			trace_table_entry(gc, entry(position));
		}
	}

	Table(const Table&) = delete;
	Table& operator=(const Table&) = delete;

	void trim()
	{
		size_t old_last = last;
		while (first < last && !is_live(first))
		{
			entries.pop_front();
			++first;
			if (first % 64 == 0)
			{
				live_words.pop_front();
			}
		}
		while (first < last && !is_live(last - 1))
		{
			entries.pop_back();
			--last;
		}
		if (first == last)
		{
			live_words.clear();
		}
		else
		{
			size_t final_word = (last - 1) / 64;
			while (first / 64 + live_words.size() - 1 > final_word)
			{
				live_words.pop_back();
			}
		}
		if (last < old_last)
		{
			for (size_t& position : cursor_positions)
			{
				position = std::min(position, last);
			}
		}
	}
};

template <typename Entry>
struct TableCursor : Cursor
{
	inline static Atom type_atom{};
	Table<Entry>* table;
	size_t slot;

	TableCursor(StructType* type, Atom target, const CursorOps* ops)
		: Cursor{type, target, ops}, table{static_cast<Table<Entry>*>(target.as_ptr())},
	slot{table->cursors.size()}
	{
		table->cursors.push_back(this);
		table->cursor_positions.push_back(table->first);
	}

	~TableCursor()
	{
		detach();
	}

	void detach()
	{
		if (!table)
		{
			return;
		}
		TableCursor* moved = table->cursors.back();
		table->cursors[slot] = moved;
		table->cursor_positions[slot] = table->cursor_positions.back();
		moved->slot = slot;
		table->cursors.pop_back();
		table->cursor_positions.pop_back();
		table = nullptr;
	}
};

template <typename Entry>
inline Table<Entry>::~Table()
{
	for (CursorType* cursor : cursors)
	{
		cursor->table = nullptr;
	}
}

using HashSet = Table<TableKey>;
using HashSetCursor = TableCursor<TableKey>;
using HashMap = Table<HashMapEntry>;
using HashMapCursor = TableCursor<HashMapEntry>;

Cursor* make_hashset_cursor(VmState& s, Atom target);
Cursor* make_hashmap_cursor(VmState& s, Atom target);

inline bool operator==(Struct& a, Struct& b)
{
	return &a == &b;
}

template <>
struct BoxUnbox<Struct>
{
	static Struct* unbox(Atom x) { return static_cast<Struct*>(x.as_ptr()); }
};

inline const ObjShape* shape_of(Atom object)
{
	if (!object.is_heap())
	{
		return nullptr;
	}
	if (object.tag() == jet_tag::struct_)
	{
		return &unbox<Struct>(object)->type->ops().shape;
	}
	const ObjShape* shape = &g_shape_by_tag[object.tag()];
	return shape->ldf_handler || shape->iter ? shape : nullptr;
}

template <auto Construct>
JET_PRESERVE_NONE void struct_constructor_handler(VM_OP_PARAMS)
{
	StructType* type = unbox<StructType>(callee);
	Struct* instance = Construct(s, type, args, stack_top);
	*args = Atom::make_tagged(jet_tag::struct_, instance);
	stack_top = stack_base + frame->top;
	DISPATCH();
}

template <auto Resolve, auto Load>
Atom struct_ref(VmState& s, Atom object, Atom key)
{
	Struct* instance = unbox<Struct>(object);
	return Load(instance, Resolve(s, instance, key));
}

Atom display_to(VmState& s, Atom value, std::string& out);
Atom write_to(VmState& s, Atom value, std::string& out);

void init_structs(VmState& s);
Atom construct_struct(VmState& s, StructType* type, Atom* first, Atom* last);

struct Prim
{
	using Fun = Atom (*)(VmState&, Atom*, Atom*);

	VmOp stub;
	Arity arity;
#ifdef JET_PROFILE
	PrimitiveProfile* profile{&g_profile.primitives.emplace_back(PrimitiveProfile{"<primitive>"})};
#endif
};

inline bool operator==(Prim& p1, Prim& p2)
{
	return p1.stub == p2.stub;
}

inline void check_arity(VmState& s, Arity a, size_t actual)
{
	if (Arity::Exactly == a.how)
	{
		JET_DIE_UNLESS(&s, actual == a.expected,
		               "procedure expects exactly {} argument(s), given {}", a.expected, actual);
	}
	else if (Arity::AtLeast == a.how)
	{
		JET_DIE_UNLESS(&s, actual >= a.expected,
		               "procedure expects at least {} argument(s), given {}", a.expected, actual);
	}
}

template <typename F>
struct PrimTraits;

template <typename R, typename... A>
struct PrimTraits<R (*)(VmState&, A...)>
{
	static constexpr size_t arity = sizeof...(A);
};

template <auto fn>
JET_PRESERVE_NONE inline void prim_stub_varargs(VM_OP_PARAMS)
{
	JET_PROFILE_PRIM;
	Atom result = fn(s, args, stack_top);
	*args = result;
	stack_top = stack_base + frame->top;
	DISPATCH();
}

template <auto fn>
JET_PRESERVE_NONE inline void prim_stub_typed(VM_OP_PARAMS)
{
	JET_PROFILE_PRIM;
	using T = PrimTraits<decltype(fn)>;
	Atom result = [&]<size_t... Is>(std::index_sequence<Is...>)
	{
		return box(fn(s, args[Is] ...));
	}(std::make_index_sequence<T::arity>{});
	*args = result;
	stack_top = stack_base + frame->top;
	DISPATCH();
}

template <auto fn>
Atom make_prim(VmState& s, Arity arity)
{
	if constexpr (std::is_same_v<decltype(fn), Prim::Fun>)
	{
		return s.gc.alloc_tagged<Prim>(s, Prim{&prim_stub_varargs<fn>, arity});
	}
	else
	{
		return s.gc.alloc_tagged<Prim>(s, Prim{&prim_stub_typed<fn>, arity});
	}
}

template <auto fn>
Atom make_prim(VmState& s)
{
	if constexpr (std::is_same_v<decltype(fn), Prim::Fun>)
	{
		return make_prim<fn>(s, n_ary());
	}
	else
	{
		return make_prim<fn>(s, exactly(PrimTraits<decltype(fn)>::arity));
	}
}

inline bool is_exact(double x)
{
	return trunc(x) == x;
}

inline bool is_integer(double x)
{
	return is_exact(x);
}

void init_number(VmState& s);

constexpr uint64_t FIELD_IC_NONE = ~static_cast<uint64_t>(0);

enum class FieldAccess : uint8_t
{
	Load,
	Store,
};

enum class FieldKeySource : uint8_t
{
	Register,
	Imm,
	I0,
	D0,
};

enum class FieldObjSource : uint8_t
{
	Register,
	I0,
};

enum class FieldValSource : uint8_t
{
	Register,
	I0,
	D0,
};

struct FieldAddr
{
	FieldKeySource key{FieldKeySource::Register};
	FieldObjSource obj{FieldObjSource::Register};
	FieldValSource val{FieldValSource::Register};
};

namespace field_addr
{
	inline constexpr FieldAddr reg{};
	inline constexpr FieldAddr imm{.key = FieldKeySource::Imm};
	inline constexpr FieldAddr key_i0{.key = FieldKeySource::I0};
	inline constexpr FieldAddr key_d0{.key = FieldKeySource::D0};
	inline constexpr FieldAddr obj_i0{.obj = FieldObjSource::I0};
	inline constexpr FieldAddr imm_obj_i0{.key = FieldKeySource::Imm, .obj = FieldObjSource::I0};
	inline constexpr FieldAddr val_i0{.val = FieldValSource::I0};
	inline constexpr FieldAddr imm_val_d0{.key = FieldKeySource::Imm, .val = FieldValSource::D0};
}

enum class FieldMiss
{
	Die,
	Hole,
	Default,
};

template <FieldAccess access, FieldAddr addr, FieldMiss miss = FieldMiss::Die>
constexpr Opcode field_opcode =
	access == FieldAccess::Store
	? (addr.key == FieldKeySource::Imm
	   ? (addr.val == FieldValSource::D0 ? Opcode::stkivd0 : Opcode::stki)
	   : addr.obj == FieldObjSource::I0 ? Opcode::stko0
	   : addr.val == FieldValSource::I0 ? Opcode::stkv0
	   : Opcode::stk)
	: miss == FieldMiss::Hole ? (addr.key == FieldKeySource::Imm ? Opcode::ldkmi : Opcode::ldkm)
	: miss == FieldMiss::Default ? (addr.key == FieldKeySource::Imm ? Opcode::ldkdi : Opcode::ldkd)
	: (addr.key == FieldKeySource::Imm
	   ? (addr.obj == FieldObjSource::I0 ? Opcode::ldkio0 : Opcode::ldki)
	   : addr.key == FieldKeySource::I0 ? Opcode::ldk0
	   : addr.key == FieldKeySource::D0 ? Opcode::ldkd0
	   : addr.obj == FieldObjSource::I0 ? Opcode::ldko0
	   : Opcode::ldk);

template <FieldMiss miss, typename Instr>
JET_ALWAYS_INLINE Atom field_miss_value(Instr* op, Atom* frame_regs)
{
	if constexpr (miss == FieldMiss::Default)
	{
		return frame_regs[op->dfl];
	}
	else
	{
		return hole();
	}
}

template <FieldAddr addr, typename Op>
JET_ALWAYS_INLINE Atom field_key(const Op* op, Atom* frame_regs, Atom i0, double unboxed_float)
{
	if constexpr (addr.key == FieldKeySource::Imm)
	{
		return Atom::from_bits(op->key);
	}
	else if constexpr (addr.key == FieldKeySource::I0)
	{
		return i0;
	}
	else if constexpr (addr.key == FieldKeySource::D0)
	{
		return Atom::from_double(unboxed_float);
	}
	else
	{
		return frame_regs[op->key];
	}
}

template <FieldAddr addr, typename Op>
JET_ALWAYS_INLINE Atom field_obj(const Op* op, Atom* frame_regs, Atom i0)
{
	if constexpr (addr.obj == FieldObjSource::I0)
	{
		return i0;
	}
	else
	{
		return frame_regs[op->obj];
	}
}

template <FieldAddr addr, typename Op>
JET_ALWAYS_INLINE Atom field_val(const Op* op, Atom* frame_regs, Atom i0, double unboxed_float)
{
	if constexpr (addr.val == FieldValSource::I0)
	{
		return i0;
	}
	else if constexpr (addr.val == FieldValSource::D0)
	{
		return Atom::from_double(unboxed_float);
	}
	else
	{
		return frame_regs[op->val];
	}
}

template <FieldAccess access>
[[noreturn]] JET_NOINLINE inline void die_field_index(VmState& s, Atom key)
{
	const char* op = access == FieldAccess::Store ? "setf!" : "ref";
	if (!is_type<jet::Type::Number>(key))
	{
		JET_DIE(&s, "{}: expected a non-negative integer index", op);
	}
	double n = unbox<Number>(key);
	if (!is_integer(n) || n < 0)
	{
		JET_DIE(&s, "{}: expected a non-negative integer index", op);
	}
	JET_DIE(&s, "{}: index out of bounds", op);
}

JET_ALWAYS_INLINE inline bool index_of_double(size_t size, double value, size_t& index)
{
	if (!(value >= 0.0 && value < static_cast<double>(size))) [[unlikely]]
	{
		return false;
	}
	size_t i{static_cast<size_t>(value)};
	if (static_cast<double>(i) != value) [[unlikely]]
	{
		return false;
	}
	index = i;
	return true;
}

template <FieldKeySource key_source, typename Instr>
JET_ALWAYS_INLINE bool index_of_key(size_t size, Atom key, Instr& op, size_t& index)
{
	if constexpr (key_source == FieldKeySource::Imm)
	{
		if (op.cached_index < size) [[likely]]
		{
			index = op.cached_index;
			return true;
		}
		JET_PROFILE_FIELD_KEY_MISS();
	}
	uint64_t value;
	if (!as_uint64(key, value)) [[unlikely]]
	{
		return false;
	}
	if (value >= size) [[unlikely]]
	{
		return false;
	}
	index = value;
	if constexpr (key_source == FieldKeySource::Imm)
	{
		op.cached_index = index;
	}
	return true;
}

template <FieldAddr addr, typename Instr>
JET_ALWAYS_INLINE bool index_of_field(size_t size, Instr* op, Atom* frame_regs, Atom i0,
                                      double unboxed_float, size_t& index)
{
	if constexpr (addr.key == FieldKeySource::D0)
	{
		return index_of_double(size, unboxed_float, index);
	}
	else
	{
		return index_of_key<addr.key>(size, field_key<addr>(op, frame_regs, i0, unboxed_float), *op, index);
	}
}

inline constexpr std::array<uint64_t, 256> U8_ATOMS = []
{
	std::array<uint64_t, 256> table{};
	for (size_t i = 0; i < 256; ++i)
	{
		table[i] = std::bit_cast<uint64_t>(static_cast<double>(i));
	}
	return table;
}();

template <typename T>
JET_ALWAYS_INLINE Atom container_load(T& container, size_t index)
{
	if constexpr (std::is_same_v<T, String>)
	{
		return box(static_cast<Character>(static_cast<uint8_t>(container[index])));
	}
	else if constexpr (std::is_same_v<T, ByteVector>)
	{
		return Atom::from_bits(U8_ATOMS[container[index]]);
	}
	else
	{
		return container[index];
	}
}

template <typename T>
JET_ALWAYS_INLINE bool container_store(T& container, size_t index, Atom value)
{
	if constexpr (std::is_same_v<T, ByteVector>)
	{
		uint8_t byte;
		if (!as_uint8(value, byte)) [[unlikely]]
		{
			return false;
		}
		container[index] = byte;
	}
	else
	{
		container[index] = value;
	}
	return true;
}

template <typename T>
struct ContainerAccess
{
	static constexpr bool is_struct = false;
	static constexpr bool caches_keys = false;
	static constexpr bool is_mutable = true;
	static constexpr int tag = dynamic_type<T>::tag;

	template <FieldAddr addr, typename Op>
	JET_ALWAYS_INLINE static bool load_fast(VmState&, Op* op, Atom* frame_regs, Atom& i0, double unboxed_float)
	{
		T& container = *unbox<T>(field_obj<addr>(op, frame_regs, i0));
		size_t index;
		if (!index_of_field<addr>(container.size(), op, frame_regs, i0, unboxed_float, index)) [[unlikely]]
		{
			return false;
		}
		i0 = container_load(container, index);
		frame_regs[op->dst] = i0;
		return true;
	}

	static Atom load_or_hole(VmState& s, Atom object, Atom key)
	{
		T& container = *unbox<T>(object);
		if (!is_type<jet::Type::Number>(key))
		{
			die_field_index<FieldAccess::Load>(s, key);
		}
		double n = unbox<Number>(key);
		if (!is_integer(n) || n < 0)
		{
			die_field_index<FieldAccess::Load>(s, key);
		}
		size_t index{static_cast<size_t>(n)};
		if (index >= container.size())
		{
			return hole();
		}
		return container_load(container, index);
	}

	template <FieldAddr addr, typename Instr>
	JET_NOINLINE JET_PRESERVE_NONE static void op_load_slow(VM_OP_PARAMS)
	{
		Instr* op{reinterpret_cast<Instr*>(pc)};
		die_field_index<FieldAccess::Load>(s, field_key<addr>(op, frame_regs, i0, unboxed_float));
	}

	template <FieldAddr addr, typename Instr>
	JET_ALWAYS_INLINE static bool store_fast(VmState&, Instr* op, Atom* frame_regs, Atom i0, double unboxed_float)
	{
		T& container = *unbox<T>(field_obj<addr>(op, frame_regs, i0));
		size_t index;
		if (!index_of_field<addr>(container.size(), op, frame_regs, i0, unboxed_float, index)) [[unlikely]]
		{
			return false;
		}
		return container_store(container, index, field_val<addr>(op, frame_regs, i0, unboxed_float));
	}

	template <FieldAddr addr, typename Instr>
	JET_NOINLINE JET_PRESERVE_NONE static void op_store_slow(VM_OP_PARAMS)
	{
		Instr* op{reinterpret_cast<Instr*>(pc)};
		T& container = *unbox<T>(field_obj<addr>(op, frame_regs, i0));
		size_t index;
		Atom key = field_key<addr>(op, frame_regs, i0, unboxed_float);
		if (!index_of_key<addr.key>(container.size(), key, *op, index))
		{
			die_field_index<FieldAccess::Store>(s, key);
		}
		JET_DIE(&s, "setf!: expected a byte value");
	}
};

struct StringAccess : ContainerAccess<String>
{
	static constexpr bool is_mutable = false;

	template <FieldAddr addr, typename Instr>
	JET_NOINLINE JET_PRESERVE_NONE static void op_store_slow(VM_OP_PARAMS)
	{
		JET_DIE(&s, "setf!: strings are immutable");
	}
};

template <typename Access>
JET_ALWAYS_INLINE bool field_receiver_matches(Atom object, uint64_t dispatch_key)
{
	if constexpr (Access::is_struct)
	{
		return object.tag_is<jet_tag::struct_>() &&
		       std::bit_cast<uint64_t>(unbox<Struct>(object)->type) == dispatch_key;
	}
	else
	{
		return object.tag_is<Access::tag>();
	}
}

template <FieldAccess access>
JET_NOINLINE JET_PRESERVE_NONE void die_field_receiver(VM_OP_PARAMS)
{
	JET_DIE(&s, "{}: unsupported receiver type", access == FieldAccess::Store ? "setf!" : "ref");
}

template <typename Access, FieldMiss miss, FieldAddr addr, typename Instr>
JET_NOINLINE JET_PRESERVE_NONE void op_field_load_miss(VM_OP_PARAMS)
{
	Instr* op{reinterpret_cast<Instr*>(pc)};
	Atom value = Access::load_or_hole(s, frame_regs[op->obj], field_key<addr>(op, frame_regs, i0, unboxed_float));
	i0 = is_hole(value) ? field_miss_value<miss>(op, frame_regs) : value;
	frame_regs[op->dst] = i0;
	pc += op_words<Instr>();
	DISPATCH();
}

template <FieldMiss miss, FieldAddr addr, typename Instr>
JET_NOINLINE JET_PRESERVE_NONE void op_field_hole_receiver(VM_OP_PARAMS)
{
	Instr* op{reinterpret_cast<Instr*>(pc)};
	i0 = field_miss_value<miss>(op, frame_regs);
	frame_regs[op->dst] = i0;
	pc += op_words<Instr>();
	DISPATCH();
}

template <FieldAccess access, FieldAddr addr, FieldMiss miss, typename Instr>
JET_PRESERVE_NONE void op_field_impl(VM_OP_PARAMS)
{
	Instr* op{reinterpret_cast<Instr*>(pc)};
	Atom object = field_obj<addr>(op, frame_regs, i0);
	if constexpr (access == FieldAccess::Load && miss != FieldMiss::Die)
	{
		if (is_hole(object)) [[unlikely]]
		{
			JET_MUSTTAIL return op_field_hole_receiver<miss, addr, Instr>(VM_OP_ARGS);
		}
	}
	const ObjShape* shape = shape_of(object);
	VmOp handler = nullptr;
	if (shape)
	{
		if constexpr (access == FieldAccess::Store)
		{
			handler = addr.key == FieldKeySource::Imm
			        ? (addr.val == FieldValSource::D0 ? shape->stfk_vd0_handler : shape->stfk_handler)
			        : addr.obj == FieldObjSource::I0  ? shape->stf_o0_handler
			        : addr.val == FieldValSource::I0  ? shape->stf_v0_handler
			                                          : shape->stf_handler;
		}
		else if constexpr (miss == FieldMiss::Die)
		{
			handler = addr.key == FieldKeySource::Imm
			        ? (addr.obj == FieldObjSource::I0 ? shape->ldfk_o0_handler : shape->ldfk_handler)
			        : addr.key == FieldKeySource::I0  ? shape->ldf_k0_handler
			        : addr.key == FieldKeySource::D0  ? shape->ldf_kd0_handler
			        : addr.obj == FieldObjSource::I0  ? shape->ldf_o0_handler
			                                          : shape->ldf_handler;
		}
		else if constexpr (miss == FieldMiss::Hole)
		{
			handler = addr.key == FieldKeySource::Imm ? shape->ldfkh_handler : shape->ldfh_handler;
		}
		else
		{
			handler = addr.key == FieldKeySource::Imm ? shape->ldfko_handler : shape->ldfo_handler;
		}
	}
	if (!handler) [[unlikely]]
	{
		JET_MUSTTAIL return die_field_receiver<access>(VM_OP_ARGS);
	}
	JET_PROFILE_FIELD_DISPATCH((field_opcode<access, addr, miss>),
	                           profile_field_receiver(object), false);
	op->dispatch_key = object.tag_is<jet_tag::struct_>()
	                      ? std::bit_cast<uint64_t>(unbox<Struct>(object)->type)
	                      : type_bits(object);
	op->cached_index = FIELD_IC_NONE;
	op->cached_key = FIELD_IC_NONE;
	pc[-1] = std::bit_cast<uint64_t>(handler);
	JET_MUSTTAIL return handler(VM_OP_ARGS);
}

template <typename Access, FieldAddr addr, FieldMiss miss, typename Instr>
JET_PRESERVE_NONE void op_field_load_fast(VM_OP_PARAMS)
{
	Instr* op{reinterpret_cast<Instr*>(pc)};
	Atom object = field_obj<addr>(op, frame_regs, i0);
	if (!field_receiver_matches<Access>(object, op->dispatch_key)) [[unlikely]]
	{
		JET_MUSTTAIL return op_field_impl<FieldAccess::Load, addr, miss, Instr>(VM_OP_ARGS);
	}
	JET_PROFILE_FIELD_DISPATCH((field_opcode<FieldAccess::Load, addr, miss>),
	                           profile_field_receiver(object), true);
	if (!Access::template load_fast<addr>(s, op, frame_regs, i0, unboxed_float)) [[unlikely]]
	{
		if constexpr (miss == FieldMiss::Die)
		{
			JET_MUSTTAIL return Access::template op_load_slow<addr, Instr>(VM_OP_ARGS);
		}
		else if constexpr (Access::caches_keys)
		{
			JET_MUSTTAIL return Access::template op_load_miss<addr, miss, Instr>(VM_OP_ARGS);
		}
		else
		{
			JET_MUSTTAIL return op_field_load_miss<Access, miss, addr, Instr>(VM_OP_ARGS);
		}
	}
	pc += op_words<Instr>();
	DISPATCH();
}

template <typename Access, FieldAddr addr, typename Instr>
JET_PRESERVE_NONE void op_field_store_fast(VM_OP_PARAMS)
{
	Instr* op{reinterpret_cast<Instr*>(pc)};
	Atom object = field_obj<addr>(op, frame_regs, i0);
	if (!field_receiver_matches<Access>(object, op->dispatch_key)) [[unlikely]]
	{
		JET_MUSTTAIL return op_field_impl<FieldAccess::Store, addr, FieldMiss::Die, Instr>(VM_OP_ARGS);
	}
	JET_PROFILE_FIELD_DISPATCH((field_opcode<FieldAccess::Store, addr, FieldMiss::Die>),
	                           profile_field_receiver(object), true);
	if (!Access::template store_fast<addr>(s, op, frame_regs, i0, unboxed_float)) [[unlikely]]
	{
		JET_MUSTTAIL return Access::template op_store_slow<addr, Instr>(VM_OP_ARGS);
	}
	pc += op_words<Instr>();
	DISPATCH();
}

template <typename Access, FieldAddr addr, typename Instr>
constexpr VmOp field_store_handler()
{
	if constexpr (Access::is_mutable)
	{
		return op_field_store_fast<Access, addr, Instr>;
	}
	else
	{
		return Access::template op_store_slow<field_addr::reg, OP_stk>;
	}
}

template <typename Access>
constexpr ObjShape make_field_shape(Atom (*ref_or_die)(VmState&, Atom, Atom),
                                    Cursor* (*iter)(VmState&, Atom))
{
	return {op_field_load_fast<Access, field_addr::reg, FieldMiss::Die, OP_ldk>,
	        op_field_load_fast<Access, field_addr::key_i0, FieldMiss::Die, OP_ldk0>,
	        op_field_load_fast<Access, field_addr::key_d0, FieldMiss::Die, OP_ldkd0>,
	        op_field_load_fast<Access, field_addr::obj_i0, FieldMiss::Die, OP_ldko0>,
	        field_store_handler<Access, field_addr::reg, OP_stk>(),
	        field_store_handler<Access, field_addr::val_i0, OP_stkv0>(),
	        field_store_handler<Access, field_addr::obj_i0, OP_stko0>(),
	        op_field_load_fast<Access, field_addr::imm, FieldMiss::Die, OP_ldki>,
	        op_field_load_fast<Access, field_addr::imm_obj_i0, FieldMiss::Die, OP_ldkio0>,
	        field_store_handler<Access, field_addr::imm, OP_stki>(),
	        field_store_handler<Access, field_addr::imm_val_d0, OP_stkivd0>(),
	        op_field_load_fast<Access, field_addr::reg, FieldMiss::Hole, OP_ldkm>,
	        op_field_load_fast<Access, field_addr::imm, FieldMiss::Hole, OP_ldkmi>,
	        op_field_load_fast<Access, field_addr::reg, FieldMiss::Default, OP_ldkd>,
	        op_field_load_fast<Access, field_addr::imm, FieldMiss::Default, OP_ldkdi>,
	        ref_or_die, Access::load_or_hole, iter};
}

template <typename op_t, Number (*to_number)(double)>
JET_ALWAYS_INLINE Atom fold(VmState& s, Atom* first, Atom* last, double result)
{
	while (first != last)
	{
		double next = slow_unbox<Number>(s, *first++);
		result = op_t()(s, result, next);
	}
	return box(to_number(result));
}

template <typename op_t, Number (*to_number)(double) = Number::from_ieee>
JET_ALWAYS_INLINE Atom folding_op(VmState& s, Atom* first, Atom* last)
{
	double result = slow_unbox<Number>(s, *first++);
	return fold<op_t, to_number>(s, first, last, result);
}

template <typename op_t, int init, Number (*to_number)(double) = Number::from_ieee>
JET_ALWAYS_INLINE Atom folding_op(VmState& s, Atom* first, Atom* last)
{
	double result = last - first < 2 ? static_cast<double>(init) : slow_unbox<Number>(s, *first++);
	return fold<op_t, to_number>(s, first, last, result);
}

template <typename op_t>
JET_ALWAYS_INLINE Atom folding_pred(VmState& s, Atom* first, Atom* last)
{
	bool result = true;
	double prev = slow_unbox<Number>(s, *first++);
	while (first != last)
	{
		double cur = slow_unbox<Number>(s, *first++);
		result = result && op_t()(prev, cur);
		prev = cur;
	}

	return box(result);
}

template <typename T, T (*op)()>
Atom arith_nullary_fun(VmState&, Atom*, Atom*)
{
	return box(Number::trusted(static_cast<double>(op())));
}

template <typename T, T (*op)(T)>
Atom arith_unary_fun(VmState& s, Atom* first, Atom*)
{
	return box(Number::from_ieee(op(slow_unbox<Number>(s, *first))));
}

template <typename T, T (*op)(VmState&, T), Number (*to_number)(double) = Number::from_ieee>
Atom arith_unary_fun(VmState& s, Atom* first, Atom*)
{
	return box(to_number(op(s, slow_unbox<Number>(s, *first))));
}

template <typename T, bool (*op)(VmState&, T)>
Atom arith_unary_pred(VmState& s, Atom* first, Atom*)
{
	return box(op(s, slow_unbox<Number>(s, *first)));
}

template <typename T, T (*op)(T, T)>
Atom arith_binary_fun(VmState& s, Atom* first, Atom*)
{
	return box(Number::from_ieee(op(slow_unbox<Number>(s, first[0]), slow_unbox<Number>(s, first[1]))));
}

template <typename T, T (*op)(VmState&, T, T), Number (*to_number)(double) = Number::from_ieee>
Atom arith_binary_fun(VmState& s, Atom* first, Atom*)
{
	return box(to_number(op(s, slow_unbox<Number>(s, first[0]), slow_unbox<Number>(s, first[1]))));
}

template <typename T>
bool compare_objects(Atom obj1, Atom obj2)
{
	decltype(BoxUnbox<T>::unbox(obj1)) a = unbox<T>(obj1);
	decltype(BoxUnbox<T>::unbox(obj2)) b = unbox<T>(obj2);
	if constexpr (std::is_pointer_v<decltype(a)>)
	{
		return *a == *b;
	}
	else
	{
		return a == b;
	}
}

void init_equivalence(VmState& s);

Atom display(VmState& s, Atom* first, Atom* last);
Atom write_to(VmState& s, Atom value, std::string& out);
void init_display_primitives(VmState& s);

void init_strings(VmState& s);
void init_chars(VmState& s);

JET_ALWAYS_INLINE inline bool is_true(Atom atom)
{
	return atom.bits != box(false).bits;
}

class Port
{
public:
	enum class Mode : uint8_t { Input, Output };

	Port(Mode m) : mode_{m} {}
	virtual void close(VmState& vm) = 0;
	virtual ~Port() = default;

	bool is_input() const { return mode_ == Mode::Input; }
	bool is_output() const { return mode_ == Mode::Output; }

private:
	Mode mode_;
};

class IPort : public Port
{
public:
	IPort() : Port{Mode::Input} {}
	virtual char read_byte() = 0;
	virtual char peek_byte() = 0;
	virtual size_t read_bytes(VmState& vm, char* p, size_t n) = 0;
	virtual bool eof() = 0;
};

class OPort : public Port
{
public:
	OPort() : Port{Mode::Output} {}
	virtual void write_bytes(VmState& vm, const char* data, size_t size) = 0;

	void write_byte(VmState& vm, char value)
	{
		write_bytes(vm, &value, 1);
	}
};

void init_port(VmState& s);

Atom make_eof();

class IPortFile : public IPort
{
public:
	explicit IPortFile(FILE* file) : f_{file} {}
	~IPortFile() override;

	char read_byte() override;
	char peek_byte() override;
	size_t read_bytes(VmState& vm, char* p, size_t n) override;

	void close(VmState& vm) override;
	bool eof() override;

private:
	FILE* f_;
};

class IPortMem : public IPort
{
public:
	explicit IPortMem(std::string_view src) : src_{src} {}

	char read_byte() override;
	char peek_byte() override;
	size_t read_bytes(VmState&, char* p, size_t n) override;

	void close(VmState&) override {}
	bool eof() override { return pos_ >= src_.size(); }

private:
	std::string_view src_;
	size_t pos_ = 0;
};

class OPortFile : public OPort
{
public:
	explicit OPortFile(VmState& s, std::string_view name);
	~OPortFile() override;

	void write_bytes(VmState& vm, const char* data, size_t size) override;
	void close(VmState& vm) override;

private:
	FILE* f_;
};

Atom read_char(VmState& s, Atom p);
void init_port_file(VmState& s);

void init_runtime(VmState& s);
void init_cmdline(VmState& s, int argc, char* argv[]);
