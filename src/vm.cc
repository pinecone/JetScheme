// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "vm.h"

#include "error.h"
#include "platform.h"
#include "runtime.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <type_traits>
#include <utility>

using GcDestructor = void (*)(void*);

template <typename T>
static constexpr GcDestructor gc_destructor_of()
{
	if constexpr (std::is_same_v<T, Struct>)
	{
		return nullptr;
	}
	return gc_destroy<T>;
}

static constexpr GcDestructor gc_destructor_table[jet_tag::TAG_MAX]{
	nullptr,
#define X(_enum, _name, _cpp) nullptr,
	JET_IMM_TYPES(X)
#undef X
	nullptr,
#define X(_name, _tag, cpp) gc_destructor_of<cpp>(),
	JET_HEAP_TYPES(X)
#undef X
};

static_assert(gc_destructor_table[jet_tag::pair] == gc_destroy<Cons>);
static_assert(gc_destructor_table[jet_tag::struct_] == nullptr);
enum class ImmPrep : uint8_t
{
	Dynamic,
	ShiftLeft,
	ShiftRight,
	Int32Mask,
};

static VmOp dispatch_table[256];
static VmOp unboxed_float_handler(Opcode opcode, UnboxedFloatMode mode);
template <Opcode op, ImmPrep imm_prep>
static VmOp prepared_float_immediate_handler(UnboxedFloatMode mode);
static VmOp ashi_handler(ImmPrep direction);
JET_PRESERVE_NONE static void op_bandi_immediate(VM_OP_PARAMS);

static bool is_unboxed_float_imm_mode(UnboxedFloatMode mode)
{
	return mode == UnboxedFloatMode::StartImm
	       || mode == UnboxedFloatMode::StartI0Imm
	       || mode == UnboxedFloatMode::Imm
	       || mode == UnboxedFloatMode::StoreImm;
}

static void validate_numeric_immediate(VmState& vm, Opcode opcode, const Code* operands)
{
	static_assert(offsetof(OP_subi, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_muli, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_divi, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_ashi, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_bandi, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_mini, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_maxi, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_cmpi, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_lti, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_lei, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_gti, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_gei, imm) == offsetof(OP_addi, imm));
	static_assert(offsetof(OP_blti, imm) == offsetof(OP_bcmpi, imm));
	static_assert(offsetof(OP_blei, imm) == offsetof(OP_bcmpi, imm));
	static_assert(offsetof(OP_bgti, imm) == offsetof(OP_bcmpi, imm));
	static_assert(offsetof(OP_bgei, imm) == offsetof(OP_bcmpi, imm));

	uint64_t bits{};
	switch (opcode)
	{
		case Opcode::addi:
		case Opcode::subi:
		case Opcode::muli:
		case Opcode::divi:
		case Opcode::ashi:
		case Opcode::bandi:
		case Opcode::mini:
		case Opcode::maxi:
		case Opcode::cmpi:
		case Opcode::lti:
		case Opcode::lei:
		case Opcode::gti:
		case Opcode::gei:
			bits = reinterpret_cast<const OP_addi*>(operands)->imm;
			break;
		case Opcode::bcmpi:
		case Opcode::blti:
		case Opcode::blei:
		case Opcode::bgti:
		case Opcode::bgei:
			bits = reinterpret_cast<const OP_bcmpi*>(operands)->imm;
			break;
		default:
			if (unboxed_float_kind(opcode) != UnboxedFloatKind::None)
			{
				const OP_unboxed_float* float_op{reinterpret_cast<const OP_unboxed_float*>(operands)};
				if (is_unboxed_float_imm_mode(float_op->mode))
				{
					bits = float_op->b;
					break;
				}
			}
			return;
	}
	JET_DIE_UNLESS(
		&vm,
		is_type<jet::Type::Number>(Atom::from_bits(bits)),
		"bytecode: immediate operand of {} is not a number",
		opcode);
}

static bool prepare_int32_immediate(uint64_t bits, int32_t& out)
{
	Atom value{Atom::from_bits(bits)};
	if (!is_type<jet::Type::Number>(value))
	{
		return false;
	}
	double number{unbox<Number>(value)};
	// Invalid values must still fail at execution, not while loading an unused function.
	if (!std::isfinite(number) || number < -0x1p63 || number >= 0x1p63)
	{
		return false;
	}
	out = static_cast<int32_t>(static_cast<int64_t>(number));
	return true;
}

static ImmPrep prepare_shift_immediate(uint64_t bits, uint32_t& magnitude)
{
	int32_t count{};
	if (!prepare_int32_immediate(bits, count))
	{
		return ImmPrep::Dynamic;
	}
	uint32_t count_bits{static_cast<uint32_t>(count)};
	// Loaded immediates hold a masked magnitude; unsigned negation handles INT32_MIN.
	magnitude = (count >= 0 ? count_bits : 0U - count_bits) & 31;
	return count >= 0 ? ImmPrep::ShiftLeft : ImmPrep::ShiftRight;
}

uint16_t Gc::register_struct_destructor(VmState& vm, StructDestructor destructor)
{
	if (!destructor)
	{
		return 0;
	}
	for (size_t slot{1}; slot < struct_destructors.size(); ++slot)
	{
		if (struct_destructors[slot] == destructor)
		{
			return static_cast<uint16_t>(slot);
		}
	}
	JET_DIE_WHEN(
		&vm,
		struct_destructors.size() > std::numeric_limits<uint16_t>::max(),
		"too many native struct destructors");
	struct_destructors.push_back(destructor);
	return static_cast<uint16_t>(struct_destructors.size() - 1);
}

JET_ALWAYS_INLINE static void destroy_object(
	uint8_t tag, uint16_t destructor_id, void* object, const StructDestructor* struct_destructor_table)
{
	if (tag == jet_tag::struct_)
	{
		if (StructDestructor destructor{struct_destructor_table[destructor_id]}; destructor)
		{
			destructor(static_cast<Struct*>(object));
		}
		return;
	}
	if (GcDestructor destructor{gc_destructor_table[tag]}; destructor)
	{
		destructor(object);
	}
}

Gc::Gc()
{
	void* mmap_base{::mmap(nullptr, ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0)};
	JET_DIE_UNLESS(nullptr, mmap_base != MAP_FAILED, "gc: mmap {} bytes failed", ARENA_SIZE);
	arena_base = static_cast<char*>(mmap_base);

	size_t bm_bytes{BITMAP_WORDS * sizeof(uint64_t)};
	void* live_base{::mmap(nullptr, bm_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0)};
	JET_DIE_UNLESS(nullptr, live_base != MAP_FAILED, "gc: mmap live_bits failed");
	live_bits = static_cast<uint64_t*>(live_base);

	void* mark_base{::mmap(nullptr, bm_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0)};
	JET_DIE_UNLESS(nullptr, mark_base != MAP_FAILED, "gc: mmap mark_bits failed");
	mark_bits = static_cast<uint64_t*>(mark_base);
}

Gc::~Gc()
{
	const StructDestructor* struct_destructor_table{struct_destructors.data()};
	for (ObjEntry* object_entry{objects}; object_entry != objects_end; ++object_entry)
	{
		void* object{arena_base + static_cast<size_t>(object_entry->cell_idx) * CELL_SIZE};
		destroy_object(object_entry->tag, object_entry->destructor_id, object, struct_destructor_table);
	}
	for (const auto& [object, entry] : huge)
	{
		destroy_object(entry.tag, entry.destructor_id, object, struct_destructor_table);
		std::free(object);
	}
	::free(objects);
	::munmap(arena_base, ARENA_SIZE);
	::munmap(live_bits, BITMAP_WORDS * sizeof(uint64_t));
	::munmap(mark_bits, BITMAP_WORDS * sizeof(uint64_t));
}

void* Gc::alloc_slow(VmState& vm, size_t allocation_size, int tag, uint16_t destructor_id)
{
	if (allocation_size >= N_BUCKETS) [[unlikely]]
	{
		return alloc_huge(vm, allocation_size, tag, destructor_id);
	}

	void* mem{nullptr};
	uint32_t start{0};

	if (freelist[tag][allocation_size])
	{
		mem = freelist[tag][allocation_size];
		freelist[tag][allocation_size] = next_free(mem);
		start = static_cast<uint32_t>((static_cast<char*>(mem) - arena_base) / CELL_SIZE);
	}
	else
	{
		JET_DIE_UNLESS(
			&vm,
			bump_cells + allocation_size <= TOTAL_CELLS,
			"gc: arena exhausted");
		start = static_cast<uint32_t>(bump_cells);
		bump_cells += allocation_size;
		mem = arena_base + static_cast<size_t>(start) * CELL_SIZE;
	}

	set_bits(live_bits, start, allocation_size);

	if (objects_end == objects_cap)
	{
		grow_objects(vm);
	}
	*objects_end++ = {
		start,
		static_cast<uint32_t>(allocation_size),
		destructor_id,
		static_cast<uint8_t>(tag)};
	++alloc_since_gc;
	return mem;
}

void* Gc::alloc_huge(VmState& vm, size_t allocation_size, int tag, uint16_t destructor_id)
{
	void* mem{checked_malloc(&vm, allocation_size * CELL_SIZE)};
	huge.emplace(
		mem,
		HugeEntry{
			static_cast<uint32_t>(allocation_size),
			destructor_id,
			static_cast<uint8_t>(tag),
			false});
	++alloc_since_gc;
	return mem;
}

void Gc::grow_objects(VmState& vm)
{
	size_t size{static_cast<size_t>(objects_end - objects)};
	size_t cap{static_cast<size_t>(objects_cap - objects)};
	size_t next{cap ? 2 * cap : 1024};
	ObjEntry* fresh{static_cast<ObjEntry*>(std::realloc(objects, next * sizeof(ObjEntry)))};
	JET_DIE_UNLESS(&vm, fresh != nullptr, "gc: out of memory growing the object table");
	objects = fresh;
	objects_end = fresh + size;
	objects_cap = fresh + next;
}

void Gc::mark_atom(uint64_t bits)
{
	Atom atom{Atom::from_bits(bits)};
	if (!atom.is_heap())
	{
		return;
	}

	size_t cell{(static_cast<char*>(atom.as_ptr()) - arena_base) / CELL_SIZE};
	if (cell >= TOTAL_CELLS) [[unlikely]]
	{
		mark_huge(atom.as_ptr());
		return;
	}
	if (!test_bit(live_bits, cell))
	{
		return;
	}
	if (test_bit(mark_bits, cell))
	{
		return;
	}

	set_bit(mark_bits, cell);
	mark_object(atom.as_ptr(), atom.tag());
}

void Gc::mark_huge(void* ptr)
{
	auto entry{huge.find(ptr)};
	if (entry == huge.end() || entry->second.marked)
	{
		return;
	}
	entry->second.marked = true;
	mark_object(ptr, entry->second.tag);
}

void Gc::mark_lambda(Lambda* lambda)
{
	for (uint16_t capture{0}; capture < lambda->n_captures; ++capture)
	{
		mark_atom(lambda->captures[capture].bits);
	}
}

void Gc::mark_object(void* ptr, int tag)
{
	switch (tag)
	{
		case jet_tag::pair:
		{
			Cons* cons{static_cast<Cons*>(ptr)};
			mark_atom(cons->car.bits);
			mark_atom(cons->cdr.bits);
			break;
		}
		case jet_tag::procedure:
		{
			mark_lambda(static_cast<Lambda*>(ptr));
			break;
		}
		case jet_tag::vector:
		{
			Vec* vector{static_cast<Vec*>(ptr)};
			for (Atom elem : *vector)
			{
				mark_atom(elem.bits);
			}
			break;
		}
		case jet_tag::slot:
		{
			Slot* slot{static_cast<Slot*>(ptr)};
			mark_atom(slot->value.bits);
			break;
		}
		case jet_tag::struct_:
		{
			Struct* object{static_cast<Struct*>(ptr)};
			mark_atom(Atom::make_tagged(jet_tag::struct_type, object->type).bits);
			switch (object->type->kind())
			{
				case StructKind::Scheme:
					static_cast<SchemeStruct*>(object)->trace(*this);
					break;
				case StructKind::Tuple:
					static_cast<Tuple*>(object)->trace(*this);
					break;
				case StructKind::HashSet:
					static_cast<HashSet*>(object)->trace(*this);
					break;
				case StructKind::HashMap:
					static_cast<HashMap*>(object)->trace(*this);
					break;
				case StructKind::Cursor:
					static_cast<Cursor*>(object)->trace(*this);
					break;
				case StructKind::Escape:
					break;
				case StructKind::Coro:
					static_cast<Coro*>(object)->trace(*this);
					break;
				case StructKind::Yield:
					static_cast<Yield*>(object)->trace(*this);
					break;
			}
			break;
		}
		case jet_tag::struct_type:
			break;
		default:
			break;
	}
}

void Gc::sweep()
{
	++epoch;
	const StructDestructor* struct_destructor_table{struct_destructors.data()};
	ObjEntry* out{objects};
	for (ObjEntry* entry{objects}; entry != objects_end; ++entry)
	{
		if (test_bit(mark_bits, entry->cell_idx))
		{
			clear_bit(mark_bits, entry->cell_idx);
			*out++ = *entry;
		}
		else
		{
			void* object{arena_base + static_cast<size_t>(entry->cell_idx) * CELL_SIZE};
			destroy_object(entry->tag, entry->destructor_id, object, struct_destructor_table);
			clear_bits(live_bits, entry->cell_idx, entry->n_cells);
			link_free(object, freelist[entry->tag][entry->n_cells]);
			freelist[entry->tag][entry->n_cells] = object;
		}
	}
	objects_end = out;

	for (auto entry{huge.begin()}; entry != huge.end();)
	{
		if (entry->second.marked)
		{
			entry->second.marked = false;
			++entry;
			continue;
		}
		destroy_object(
			entry->second.tag,
			entry->second.destructor_id,
			entry->first,
			struct_destructor_table);
		std::free(entry->first);
		entry = huge.erase(entry);
	}

	size_t next{HEAP_GROWTH_FACTOR * (objects_end - objects + huge.size())};
	alloc_since_gc = 0;
	gc_threshold = next < MIN_GC_THRESHOLD ? MIN_GC_THRESHOLD : static_cast<uint32_t>(next);
}

void collect(VmState& vm)
{
	JET_PROFILE_GC;
	JET_PROFILE_GC_TIMER;
	Gc& gc{vm.gc};

	// Scan every frame-claimed slot, not just up to stack_top: enclosing frames
	// reach above the innermost extent, and marking their stale slots keeps the
	// referents alive so no slot below the frontier ever dangles.
	Atom* scan_frontier{vm.stack_top};
	for (Frame& frame : vm.frames)
	{
		if (vm.stack_base + frame.top > scan_frontier)
		{
			scan_frontier = vm.stack_base + frame.top;
		}
	}

	for (Atom* slot{vm.stack_base}; slot < scan_frontier; ++slot)
	{
		gc.mark_atom(slot->bits);
	}

	for (Frame& frame : vm.frames)
	{
		if (frame.closure)
		{
			Atom proc_atom{Atom::make_tagged(jet_tag::procedure, frame.closure)};
			gc.mark_atom(proc_atom.bits);
		}
	}

	for (size_t constant{0}; constant < vm.n_constants; ++constant)
	{
		gc.mark_atom(vm.constants[constant].bits);
	}

	vm.env.scan([&gc](Atom& value) { gc.mark_atom(value.bits); });

	for (Coro* coro : vm.running)
	{
		gc.mark_atom(Atom::make_tagged(jet_tag::struct_, coro).bits);
	}

	gc.sweep();

	std::memset(scan_frontier, 0, static_cast<size_t>(vm.stack_watermark - scan_frontier) * sizeof(Atom));
	vm.stack_watermark = scan_frontier;
}

const LambdaDebug::Line* LambdaDebug::find_line(size_t off) const
{
	return find_line(off, code_size);
}

const LambdaDebug::Line* LambdaDebug::find_line(size_t off, size_t code_size_limit) const
{
	if (lines.empty() || off >= code_size_limit)
	{
		return nullptr;
	}
	auto it{std::upper_bound(
		lines.begin(),
		lines.end(),
		off,
		[](size_t offset, const Line& line) { return offset < line.off; })};
	return it == lines.begin() ? nullptr : &*--it;
}

const Code* frame_code_start(const VmState& vm, const Frame& frame, const Code* instruction)
{
	if (frame.closure != nullptr)
	{
		return frame.closure->code;
	}
	if (vm.toplevel_code != nullptr
	    && instruction >= vm.toplevel_code
	    && instruction < vm.toplevel_code + vm.toplevel_code_size)
	{
		return vm.toplevel_code;
	}
	return nullptr;
}

JET_COLD static void print_stack_frame(VmState& vm, Frame& frame)
{
	const Code* key{frame_code_start(vm, frame, frame.code)};
	if (key == nullptr)
	{
		return;
	}
	auto found{vm.debug.code.find(key)};
	if (found == vm.debug.code.end())
	{
		return;
	}
	const LambdaDebug& debug{found->second};
	std::string_view name{debug.name};
	if (name.empty())
	{
		name = frame.closure == nullptr ? "<toplevel>" : "<lambda>";
	}
	const LambdaDebug::Line* line{nullptr};
	if (frame.code > key)
	{
		line = debug.find_line(static_cast<size_t>(frame.code - 1 - key));
	}
	if (line == nullptr || line->file >= vm.debug.files.size())
	{
		print(stderr, "	 {}\n", name);
		return;
	}
	const std::string& file{vm.debug.files[line->file]};
	print(stderr, "	 {} at {}:{}\n", name, file, line->line);
}

[[noreturn]] JET_NOINLINE void die_type_mismatch(VmState& vm, Atom value, jet::Type want_type)
{
	std::string_view want{type_name(want_type)};
	std::string_view got{type_name(value.type())};
	JET_DIE(&vm, "expected <{}>, got <{}>", want, got);
}

JET_COLD void print_stack_trace(VmState* vm)
{
	if (vm == nullptr)
	{
		return;
	}
	std::fputs("stack trace (innermost first):\n", stderr);
	for (size_t coro{vm->running.size()}; coro-- > 0;)
	{
		// A running coroutine's frames live in the next inner coroutine's SavedStack:
		// switch_stack exchanges them, so outer frames are parked one level down.
		Stack<Frame>& frames{
			coro + 1 == vm->running.size()
				? vm->frames
				: vm->running[coro + 1]->stack.frames};
		size_t frame{frames.size()};
		while (frame-- > 0)
		{
			print_stack_frame(*vm, frames[frame]);
		}
	}
}

const uint8_t* parse_debug_section(
	VmState* vm,
	const uint8_t* cursor,
	const uint8_t* end,
	std::vector<std::string>& files,
	std::vector<LambdaDebug>& source_maps)
{
	auto&& require = [&](size_t n_bytes_needed)
	{
		JET_DIE_UNLESS(vm, static_cast<size_t>(end - cursor) >= n_bytes_needed, "invalid debug section");
	};
	uint32_t n_files{0};
	require(sizeof(n_files));
	std::memcpy(&n_files, cursor, sizeof(n_files));
	cursor += sizeof(n_files);
	files.reserve(std::min<uint32_t>(n_files, static_cast<uint32_t>(end - cursor)));
	for (uint32_t i{0}; i < n_files; ++i)
	{
		const void* nul{memchr(cursor, '\0', static_cast<size_t>(end - cursor))};
		JET_DIE_UNLESS(vm, nul != nullptr, "invalid debug section");
		const char* name{reinterpret_cast<const char*>(cursor)};
		cursor = static_cast<const uint8_t*>(nul) + 1;
		files.emplace_back(name);
	}
	uint32_t n_source_maps{0};
	require(sizeof(n_source_maps));
	std::memcpy(&n_source_maps, cursor, sizeof(n_source_maps));
	cursor += sizeof(n_source_maps);
	source_maps.reserve(std::min<uint32_t>(n_source_maps, static_cast<uint32_t>(end - cursor)));
	for (uint32_t i{0}; i < n_source_maps; ++i)
	{
		uint32_t n_entries{0};
		require(sizeof(n_entries));
		std::memcpy(&n_entries, cursor, sizeof(n_entries));
		cursor += sizeof(n_entries);
		std::vector<LambdaDebug::Line> lines;
		lines.reserve(std::min<uint32_t>(n_entries,
																		 static_cast<uint32_t>((end - cursor) / sizeof(LambdaDebug::Line))));
		for (uint32_t j{0}; j < n_entries; ++j)
		{
			LambdaDebug::Line line;
			require(sizeof(line));
			std::memcpy(&line, cursor, sizeof(line));
			cursor += sizeof(line);
			lines.push_back(line);
		}
		LambdaDebug entry{};
		entry.lines = std::move(lines);
		source_maps.push_back(std::move(entry));
	}
	return cursor;
}

BytecodeLayout parse_bytecode_layout(VmState* vm, const uint8_t* bytecode, size_t n_bytes)
{
	JET_DIE_UNLESS(vm, n_bytes >= sizeof(BytecodeHeader), "invalid bytecode: truncated header");
	BytecodeLayout layout{};
	std::memcpy(&layout.header, bytecode, sizeof(layout.header));
	JET_DIE_UNLESS(vm, layout.header.debug_offset <= n_bytes
	               && layout.header.debug_offset >= sizeof(BytecodeHeader),
	               "invalid bytecode: debug_offset out of range");
	size_t pre_debug{static_cast<size_t>(layout.header.debug_offset) - sizeof(BytecodeHeader)};
	JET_DIE_UNLESS(vm, layout.header.code_words <= pre_debug / sizeof(Code),
	               "invalid bytecode: code section out of range");
	JET_DIE_UNLESS(vm, code_range_valid(layout.header.toplevel_word_off,
	                                    layout.header.toplevel_words,
	                                    layout.header.code_words),
	               "invalid bytecode: toplevel code range out of bounds");
	size_t code_bytes{static_cast<size_t>(layout.header.code_words) * sizeof(Code)};
	layout.pool_begin = bytecode + sizeof(BytecodeHeader);
	layout.code_begin = bytecode + layout.header.debug_offset - code_bytes;
	layout.pool_end = layout.code_begin;
	layout.debug_begin = bytecode + layout.header.debug_offset;
	layout.debug_end = bytecode + n_bytes;
	return layout;
}

LoadedProgram load_program(VmState& vm, const uint8_t* bytecode, size_t n_bytes)
{
	LoadedProgram prog;
	BytecodeLayout layout{parse_bytecode_layout(&vm, bytecode, n_bytes)};
	const BytecodeHeader& header{layout.header};
	prog.image = CodeImage{layout.code_begin, static_cast<size_t>(header.code_words)};
	prog.n_toplevel_slots = header.n_toplevel_slots;

	std::vector<LambdaDebug> source_maps;
	parse_debug_section(&vm, layout.debug_begin, layout.debug_end, vm.debug.files, source_maps);

	struct CodeRange { Code* start; Code* stop; };
	std::vector<CodeRange> ranges;

	const uint8_t* pool_ptr{layout.pool_begin};
	size_t next_source_map{0};
	auto&& decode_constant = [&](const uint8_t* cursor, Atom& out) -> const uint8_t*
	{
		ConstTag tag{static_cast<ConstTag>(*cursor++)};
		switch (tag)
		{
			case ConstTag::Number:
			{
				PoolNumber entry;
				std::memcpy(&entry, cursor, sizeof(entry));
				out = box(Number::from_ieee(entry.value));
				return cursor + sizeof(entry);
			}
			case ConstTag::Boolean:
			{
				PoolBoolean entry;
				std::memcpy(&entry, cursor, sizeof(entry));
				out = box(static_cast<bool>(entry.value));
				return cursor + sizeof(entry);
			}
			case ConstTag::Character:
			{
				PoolCharacter entry;
				std::memcpy(&entry, cursor, sizeof(entry));
				out = box(entry.value);
				return cursor + sizeof(entry);
			}
			case ConstTag::String:
			{
				PoolString entry;
				std::memcpy(&entry, cursor, sizeof(entry));
				cursor += sizeof(entry);
				out = vm.gc.alloc_tagged<String>(vm, reinterpret_cast<const char*>(cursor), entry.n_bytes);
				return cursor + entry.n_bytes;
			}
			case ConstTag::Symbol:
			{
				const char* text{reinterpret_cast<const char*>(cursor)};
				out = box(vm.symbols.intern(text));
				return cursor + strlen(text) + 1;
			}
			case ConstTag::EmptyList:
				out = box(EmptyList{});
				return cursor;
			case ConstTag::Unknown:
				out = Atom{};
				return cursor;
			case ConstTag::GlobalName:
			{
				const char* name{reinterpret_cast<const char*>(cursor)};
				Atom* atom{vm.env.lookup(name)};
				JET_DIE_UNLESS(&vm, atom, "unknown primitive in pool: <{}>", name);
				out = *atom;
				return cursor + strlen(name) + 1;
			}
			case ConstTag::Lambda:
			{
				PoolLambda lam;
				std::memcpy(&lam, cursor, sizeof(lam));
				cursor += sizeof(lam);
				Arity arity{lam.is_n_ary ? n_ary() : exactly(lam.arity)};
				JET_DIE_UNLESS(&vm, code_range_valid(lam.code_word_off, lam.code_words, header.code_words),
					"invalid bytecode: lambda code range out of bounds");
				Code* lambda_code{prog.image.words + lam.code_word_off};
				const char* lambda_name{reinterpret_cast<const char*>(cursor)};
				cursor += strlen(lambda_name) + 1;
				JET_DIE_UNLESS(&vm, next_source_map < source_maps.size(), "invalid debug section");
				LambdaDebug entry{std::move(source_maps[next_source_map])};
				++next_source_map;
				entry.name = lambda_name;
				entry.code_size = static_cast<size_t>(lam.code_words);
				vm.debug.code.emplace(lambda_code, std::move(entry));
				ranges.push_back({lambda_code, lambda_code + lam.code_words});
				out = Lambda::alloc(vm, lambda_code, arity, lam.n_locals, static_cast<uint16_t>(0));
				return cursor;
			}
		}
		JET_DIE(&vm, "unknown constant-pool tag <{}>", static_cast<int>(tag));
	};
	prog.constants.reserve(header.n_constants);
	for (uint32_t i{0}; i < header.n_constants; ++i)
	{
		Atom value{Atom{}};
		pool_ptr = decode_constant(pool_ptr, value);
		prog.constants.push_back(value);
	}
	JET_DIE_UNLESS(&vm, pool_ptr == layout.pool_end, "invalid bytecode: constant pool size mismatch");
	Code* toplevel_code{prog.image.words + header.toplevel_word_off};
	JET_DIE_UNLESS(&vm, next_source_map + 1 == source_maps.size(), "invalid debug section");
	LambdaDebug toplevel{std::move(source_maps[next_source_map])};
	toplevel.code_size = static_cast<size_t>(header.toplevel_words);
	vm.toplevel_code = toplevel_code;
	vm.toplevel_code_size = toplevel.code_size;
	vm.debug.code.emplace(toplevel_code, std::move(toplevel));
	ranges.push_back({toplevel_code, toplevel_code + header.toplevel_words});

	// Prepare profile & trace tables before handler patching overwrites opcode tags.
	JET_PROFILE_PREPARE(vm, prog.image.words, prog.image.n_words);
#ifdef JET_TRACE
	vm.debug.trace_code_begin = prog.image.words;
	vm.debug.trace_ops.assign(prog.image.n_words, 0);
#endif

	auto&& link_opcode_handlers = [&](Code* body, Code* stop)
	{
		Code* code{body};
		while (code < stop)
		{
			uint8_t opcode{static_cast<uint8_t>(*code)};
#ifdef JET_TRACE
			vm.debug.trace_ops[static_cast<size_t>(code - prog.image.words)] = opcode;
#endif
			size_t step{opcode_step(opcode, code + OPCODE_WORDS)};
			uint8_t pool_ref_word{OPCODE_POOL_REF_WORD[opcode]};
			if (pool_ref_word != 0xFF)
			{
				Code& atom_field{code[OPCODE_WORDS + pool_ref_word]};
				if (is_pool_ref(atom_field))
				{
					uint32_t index{pool_ref_index(atom_field)};
					JET_DIE_UNLESS(&vm, index < prog.constants.size(),
						"constant pool index {} out of range", index);
					atom_field = prog.constants[index].bits;
				}
			}

			Opcode op_kind{static_cast<Opcode>(opcode)};
			validate_numeric_immediate(vm, op_kind, code + OPCODE_WORDS);

			VmOp handler{dispatch_table[opcode]};
			if (op_kind == Opcode::ashi)
			{
				OP_ashi* operands{reinterpret_cast<OP_ashi*>(code + OPCODE_WORDS)};
				uint32_t magnitude{};
				ImmPrep direction{prepare_shift_immediate(operands->imm, magnitude)};
				if (direction != ImmPrep::Dynamic)
				{
					operands->imm = magnitude;
					handler = ashi_handler(direction);
				}
			}
			else if (op_kind == Opcode::bandi)
			{
				OP_bandi* operands{reinterpret_cast<OP_bandi*>(code + OPCODE_WORDS)};
				int32_t mask{};
				if (prepare_int32_immediate(operands->imm, mask))
				{
					operands->imm = static_cast<uint32_t>(mask);
					handler = op_bandi_immediate;
				}
			}
			else if (unboxed_float_kind(op_kind) != UnboxedFloatKind::None)
			{
				OP_unboxed_float* operands{reinterpret_cast<OP_unboxed_float*>(code + OPCODE_WORDS)};
				handler = unboxed_float_handler(op_kind, operands->mode);
				bool is_imm_mode{is_unboxed_float_imm_mode(operands->mode)};
				if (op_kind == Opcode::ashf && is_imm_mode)
				{
					uint32_t magnitude{};
					ImmPrep direction{prepare_shift_immediate(operands->b, magnitude)};
					if (direction != ImmPrep::Dynamic)
					{
						operands->b = magnitude;
						handler = direction == ImmPrep::ShiftLeft
							? prepared_float_immediate_handler<Opcode::ashf, ImmPrep::ShiftLeft>(operands->mode)
							: prepared_float_immediate_handler<Opcode::ashf, ImmPrep::ShiftRight>(operands->mode);
					}
				}
				else if (op_kind == Opcode::bandf && is_imm_mode)
				{
					int32_t mask{};
					if (prepare_int32_immediate(operands->b, mask))
					{
						operands->b = static_cast<uint32_t>(mask);
						handler = prepared_float_immediate_handler<Opcode::bandf, ImmPrep::Int32Mask>(operands->mode);
					}
				}
			}
			*code = std::bit_cast<uint64_t>(handler);
			code += step;
		}
	};
	for (const CodeRange& r : ranges)
	{
		link_opcode_handlers(r.start, r.stop);
	}
	prog.code = toplevel_code;
	return prog;
}

enum class CopyVariadic
{
	No,
	Yes,
};

template <CopyVariadic variadic, size_t... counts>
JET_ALWAYS_INLINE static void copy_atoms(
	Atom* dst,
	const Atom* src,
	size_t count,
	std::index_sequence<counts...>)
{
	if (((count == counts && (std::memmove(dst, src, counts * sizeof(Atom)), true)) || ...))
	{
		return;
	}
	if constexpr (variadic == CopyVariadic::Yes)
	{
		std::memmove(dst, src, count * sizeof(Atom));
	}
}

template <size_t max_unrolled, CopyVariadic variadic>
JET_ALWAYS_INLINE static void copy_atoms(Atom* dst, const Atom* src, size_t count)
{
	copy_atoms<variadic>(dst, src, count, std::make_index_sequence<max_unrolled + 1>{});
}

enum class CallTail
{
	No,
	Yes,
};

// Return addresses installed at coroutine stack bottoms (`retr`), at frames
// suspended by a tail-position yield (`retn`), and under a host call
// (`reth`); none exists in compiled code.
static Code g_retc_code[OPCODE_WORDS];
static Code g_retu_code[OPCODE_WORDS];
static Code g_return_to_host_code[OPCODE_WORDS];

uint8_t vm_trampoline_opcode(const VmState* vm, const Code* instruction)
{
	if (instruction == g_retc_code) return static_cast<uint8_t>(Opcode::retr);
	if (instruction == g_retu_code) return static_cast<uint8_t>(Opcode::retn);
	if (instruction == g_return_to_host_code) return static_cast<uint8_t>(Opcode::reth);
	if (vm != nullptr && instruction == vm->halt_code) return static_cast<uint8_t>(Opcode::hlt);
	return static_cast<uint8_t>(Opcode::retx);
}

JET_NOINLINE static void grow_stack(VmState& vm, Atom* needed_top)
{
	size_t needed{static_cast<size_t>(needed_top - vm.stack_base) + STACK_SLACK};
	size_t capacity{static_cast<size_t>(vm.stack_end - vm.stack_base)};
	size_t new_capacity{capacity};
	while (new_capacity < needed)
	{
		new_capacity *= 2;
	}

	std::unique_ptr<Atom[]> bigger{new Atom[new_capacity]};
	std::memcpy(bigger.get(), vm.stack_base, capacity * sizeof(Atom));

	Atom* old_base{vm.stack_base};
	vm.stack_top = bigger.get() + (vm.stack_top - old_base);
	vm.stack_watermark = bigger.get() + (vm.stack_watermark - old_base);
	vm.stack_end = bigger.get() + new_capacity;
	vm.stack_base = bigger.get();
	vm.stack = std::move(bigger);
}

template <CallTail tail>
JET_NOINLINE JET_PRESERVE_NONE static void op_enter_lambda_slow(VM_OP_PARAMS)
{
	auto&& pack_args_to_list = [&s](Atom* first, Atom* last) -> Atom
	{
		Atom result{box(EmptyList{})};
		while (first != last)
		{
			result = cons(s, *--last, result);
		}
		return result;
	};
	auto&& install_args = [&](Lambda& lambda, size_t base, Atom* call_args, size_t nargs) -> size_t
	{
		bool nary{is_nary(lambda.arity)};
		size_t n_copy{nary ? lambda.arity.expected : nargs};
		Atom* dst{stack_base + base};
		copy_atoms<4, CopyVariadic::Yes>(dst, call_args, n_copy);
		if (nary) [[unlikely]]
		{
			dst[n_copy] = pack_args_to_list(call_args + n_copy, call_args + nargs);
			return n_copy + 1;
		}
		return n_copy;
	};
	Lambda& lambda{*unbox<Lambda>(callee)};
	size_t nargs{static_cast<size_t>(stack_top - args)};
	size_t base{tail == CallTail::Yes ? frame->base : static_cast<size_t>(args - stack_base)};
	if constexpr (tail == CallTail::Yes)
	{
		install_args(lambda, base, args, nargs);
		frame->code = lambda.code;
		frame->closure = &lambda;
		frame->top = base + lambda.n_locals;
	}
	else
	{
		// Non-tail args were evaluated in place at base: only nary rest-packing
		// remains.
		if (is_nary(lambda.arity)) [[unlikely]]
		{
			size_t n_copy{lambda.arity.expected};
			stack_base[base + n_copy] = pack_args_to_list(args + n_copy, args + nargs);
		}
		frame = &s.frames.push();
		frame->code = lambda.code;
		frame->closure = &lambda;
		frame->base = base;
		frame->top = base + lambda.n_locals;
	}
	frame_regs = stack_base + base;
	stack_top = stack_base + base + lambda.n_locals;
	if (stack_top > s.stack_watermark) [[unlikely]]
	{
		if (stack_top > s.stack_end - STACK_SLACK) [[unlikely]]
		{
			grow_stack(s, stack_top);
			stack_base = s.stack_base;
			frame_regs = stack_base + base;
			stack_top = stack_base + base + lambda.n_locals;
		}
		s.stack_watermark = stack_top;
	}
	pc = lambda.code;
	DISPATCH();
}

static constexpr size_t FAST_ARGS = 16;

template <CallTail tail, class Ic = void>
JET_ALWAYS_INLINE JET_PRESERVE_NONE static void op_enter_lambda_fast(VM_OP_PARAMS)
{
	JET_PROFILE_LAMBDA;
	Lambda& lambda{*unbox<Lambda>(callee)};
	Code* code{nullptr};
	size_t n_locals{0};
	if constexpr (std::is_void_v<Ic>)
	{
		size_t nargs{static_cast<size_t>(stack_top - args)};
		if (is_nary(lambda.arity) || (tail == CallTail::Yes && nargs > FAST_ARGS)) [[unlikely]]
		{
			JET_MUSTTAIL return op_enter_lambda_slow<tail>(VM_OP_ARGS);
		}
		code = lambda.code;
		n_locals = lambda.n_locals;
	}
	else
	{
		const Ic* op{reinterpret_cast<const Ic*>(pc - op_words<Ic>())};
		uint64_t code_bits{op->ic_code};
		code = std::bit_cast<Code*>(code_bits);
		n_locals = op->ic_n_locals;
	}
	size_t base{tail == CallTail::Yes ? frame->base : static_cast<size_t>(args - stack_base)};
	if (stack_base + base + n_locals > s.stack_watermark) [[unlikely]]
	{
		JET_MUSTTAIL return op_enter_lambda_slow<tail>(VM_OP_ARGS);
	}
	Atom* dst{stack_base + base};

	if constexpr (tail == CallTail::Yes)
	{
		copy_atoms<FAST_ARGS, CopyVariadic::No>(dst, args, static_cast<size_t>(stack_top - args));
		frame->code = code;
		frame->closure = &lambda;
		frame->top = base + n_locals;
	}
	else
	{
		if (!s.frames.can_push()) [[unlikely]]
		{
			JET_MUSTTAIL return op_enter_lambda_slow<CallTail::No>(VM_OP_ARGS);
		}
		frame = &s.frames.push_unchecked();
		frame->code = code;
		frame->closure = &lambda;
		frame->base = base;
		frame->top = base + n_locals;
	}
	frame_regs = stack_base + base;

	stack_top = stack_base + base + n_locals;
	pc = code;
	DISPATCH();
}

inline Arity struct_arity(StructType* type)
{
	return type->arity();
}

JET_NOINLINE JET_PRESERVE_NONE static void op_enter_escape(VM_OP_PARAMS)
{
	Escape* escape{static_cast<Escape*>(unbox<Struct>(callee))};
	JET_DIE_UNLESS(&s, escape->host_token == s.host_token, "escape crossed a host entry boundary");
	Atom value{args[0]};

	Coro* owner{escape->owner};
	JET_DIE_UNLESS(
		&s,
		owner->running_index < s.running.size() && s.running[owner->running_index] == owner,
		"escape used outside the extent of its let/ec");
	size_t after_owner{owner->running_index + 1};
	if (s.running.size() > after_owner)
	{
		// The let/ec frame is on an outer stack. The first coroutine the owner resumed
		// holds the owner's fields; switch to them. Each removed coroutine keeps the
		// storage it holds, fails the membership check forever, and dies on resume.
		Coro* holder{s.running[after_owner]};
		s.stack_top = stack_top;
		s.switch_stack(holder->stack);
		s.running.truncate(after_owner);
		stack_base = s.stack_base;
		stack_top = s.stack_top;
	}

	JET_DIE_UNLESS(
		&s,
		escape->n_frames <= s.frames.size()
		&& s.frames.begin()[escape->n_frames - 1].code == escape->retk_code,
		"escape used outside the extent of its let/ec");
	s.frames.truncate(escape->n_frames);
	frame = &s.frames.back();
	frame->code = escape->resume_pc;
	frame_regs = stack_base + frame->base;
	stack_top = stack_base + frame->top;
	frame_regs[escape->dst] = value;
	pc = escape->resume_pc;
	DISPATCH();
}

template <CallTail tail>
JET_NOINLINE JET_PRESERVE_NONE static void op_enter_yield(VM_OP_PARAMS)
{
	Yield* yield{static_cast<Yield*>(unbox<Struct>(callee))};
	Coro* coro{static_cast<Coro*>(yield->target)};
	JET_DIE_UNLESS(&s, s.running.back() == coro, "yield used outside its coroutine");
	Atom yielded{args[0]};

	s.running.pop();
	coro->state = CoroState::Suspended;
	if constexpr (tail == CallTail::Yes)
	{
		// A tail-position yield has no code after the call; resume returns unknown
		// from the suspended frame instead.
		frame->code = g_retu_code;
	}
	else
	{
		// The yield expression's value: written now, read only after resume.
		args[0] = Atom{};
	}

	s.stack_top = stack_top;
	s.switch_stack(coro->stack);
	stack_base = s.stack_base;
	frame = &s.frames.back();
	frame_regs = stack_base + frame->base;
	stack_top = stack_base + frame->top;
	frame_regs[coro->dst] = yielded;
	pc = coro->consequent_pc;
	DISPATCH();
}

JET_NOINLINE JET_PRESERVE_NONE static void die_not_callable(VM_OP_PARAMS)
{
	std::string_view name{type_name(callee.type())};
	JET_DIE(&s, "cannot call <{}>", name);
}

template <CallTail tail>
JET_NOINLINE JET_PRESERVE_NONE static void op_call_slow(VM_OP_PARAMS)
{
	if (is_type<jet::Type::Procedure>(callee))
	{
		Lambda* lambda{unbox<Lambda>(callee)};
		check_arity(s, lambda->arity, stack_top - args);
		JET_MUSTTAIL return op_enter_lambda_fast<tail>(VM_OP_ARGS);
	}
	if (is_type<jet::Type::Primitive>(callee))
	{
		Prim* prim{unbox<Prim>(callee)};
		check_arity(s, prim->arity, stack_top - args);
		JET_MUSTTAIL return prim->stub(VM_OP_ARGS);
	}
	if (is_type<jet::Type::StructType>(callee))
	{
		StructType* type{unbox<StructType>(callee)};
		Arity arity{struct_arity(type)};
		check_arity(s, arity, static_cast<size_t>(stack_top - args));
		JET_MUSTTAIL return type->ops().constructor(VM_OP_ARGS);
	}
	if (!is_type<jet::Type::Struct>(callee)) [[unlikely]]
	{
		JET_MUSTTAIL return die_not_callable(VM_OP_ARGS);
	}
	StructKind kind{unbox<Struct>(callee)->type->kind()};
	if (kind == StructKind::Escape)
	{
		check_arity(s, exactly(1), static_cast<size_t>(stack_top - args));
		JET_MUSTTAIL return op_enter_escape(VM_OP_ARGS);
	}
	if (kind == StructKind::Yield)
	{
		check_arity(s, exactly(1), static_cast<size_t>(stack_top - args));
		JET_MUSTTAIL return op_enter_yield<tail>(VM_OP_ARGS);
	}
	JET_MUSTTAIL return die_not_callable(VM_OP_ARGS);
}

JET_NOINLINE JET_PRESERVE_NONE static void op_gc_slow(VM_OP_PARAMS)
{
	s.stack_top = stack_top;
	collect(s);
	VmOp handler{std::bit_cast<VmOp>(pc[-1])};
	JET_MUSTTAIL return handler(VM_OP_ARGS);
}

ObjShape g_shape_by_tag[jet_tag::HEAP_END]{};

JET_NOINLINE JET_PRESERVE_NONE static void die_iter_exhausted(VM_OP_PARAMS)
{
	JET_DIE(&s, "%if/next!: cursor is exhausted");
}

JET_NOINLINE JET_PRESERVE_NONE static void die_iter_expected_cursor(VM_OP_PARAMS)
{
	JET_DIE(&s, "%if/next!: expected a cursor");
}

template <int outputs>
JET_NOINLINE JET_PRESERVE_NONE static void die_iter_bad_outputs(VM_OP_PARAMS)
{
	JET_DIE(&s, "%if/next!: cursor does not supply {} outputs", outputs);
}

enum class IterResult
{
	Yielded,
	Exhausted,
	Invalid,
};

template <typename Op, int outputs>
JET_PRESERVE_NONE static void op_iter_next_coro(VM_OP_PARAMS);

template <typename Op, int outputs>
JET_PRESERVE_NONE static void op_iter_impl(VM_OP_PARAMS)
{
	Op* op{reinterpret_cast<Op*>(pc)};
	Atom value{frame_regs[op->cursor]};
	if (!value.tag_is<jet_tag::struct_>()) [[unlikely]]
	{
		JET_MUSTTAIL return die_iter_expected_cursor(VM_OP_ARGS);
	}
	if (unbox<Struct>(value)->type->kind() == StructKind::Coro)
	{
		// The coroutine `StructType` is held by the permanent `%coroutine` `Env` binding.
		uint64_t type_key{std::bit_cast<uint64_t>(unbox<Struct>(value)->type)};
		JET_PROFILE_MISS(op->dispatch_key, type_key);
		op->dispatch_key = type_key;
		VmOp coro_handler{op_iter_next_coro<Op, outputs>};
		pc[-1] = std::bit_cast<uint64_t>(coro_handler);
		JET_MUSTTAIL return op_iter_next_coro<Op, outputs>(VM_OP_ARGS);
	}
	if (unbox<Struct>(value)->type->kind() != StructKind::Cursor) [[unlikely]]
	{
		JET_MUSTTAIL return die_iter_expected_cursor(VM_OP_ARGS);
	}
	Cursor* cursor{static_cast<Cursor*>(unbox<Struct>(value))};
	JET_PROFILE_MISS(op->dispatch_key, std::bit_cast<uint64_t>(cursor->type));
	VmOp handler{outputs == 1 ? cursor->ops->next1 : cursor->ops->next2};
	if (!handler) [[unlikely]]
	{
		JET_MUSTTAIL return die_iter_bad_outputs<outputs>(VM_OP_ARGS);
	}
	// Each cursor StructType is held by a permanent Env binding (%vector-cursor,
	// %hashset-cursor, %hashmap-cursor), so the type pointer outlives every cursor
	// and cannot be recycled behind this key.
	op->dispatch_key = std::bit_cast<uint64_t>(cursor->type);
	pc[-1] = std::bit_cast<uint64_t>(handler);
	JET_MUSTTAIL return handler(VM_OP_ARGS);
}

// Detaching unlinks the cursor from the container's parallel cursor arrays, which is
// not call-free; it runs once per loop, so it stays out of the per-element handler.
template <typename Access>
JET_NOINLINE JET_PRESERVE_NONE static void op_iter_next_slow(VM_OP_PARAMS)
{
	using Op = typename Access::Op;
	Op* op{reinterpret_cast<Op*>(pc)};
	static_cast<typename Access::CursorType*>(unbox<Struct>(frame_regs[op->cursor]))->detach();
	pc += op_words<Op>() + op->size;
	DISPATCH();
}

template <typename Access>
JET_PRESERVE_NONE static void op_iter_next_fast(VM_OP_PARAMS)
{
	using Op = typename Access::Op;
	Op* op{reinterpret_cast<Op*>(pc)};
	Atom value{frame_regs[op->cursor]};
	if (!value.tag_is<jet_tag::struct_>()
	    || op->dispatch_key != std::bit_cast<uint64_t>(unbox<Struct>(value)->type)) [[unlikely]]
	{
		JET_MUSTTAIL return op_iter_impl<Op, Access::outputs>(VM_OP_ARGS);
	}
	typename Access::CursorType* cursor{static_cast<typename Access::CursorType*>(unbox<Struct>(value))};
	IterResult result{Access::next_fast(op, frame_regs, cursor)};
	if (result == IterResult::Yielded) [[likely]]
	{
		pc += op_words<Op>();
		DISPATCH();
	}
	if (result == IterResult::Exhausted)
	{
		JET_MUSTTAIL return op_iter_next_slow<Access>(VM_OP_ARGS);
	}
	JET_MUSTTAIL return Access::die(VM_OP_ARGS);
}

JET_NOINLINE JET_PRESERVE_NONE static void die_iter_vector_index(VM_OP_PARAMS)
{
	OP_itn1* op{reinterpret_cast<OP_itn1*>(pc)};
	VectorCursor* cursor{static_cast<VectorCursor*>(unbox<Struct>(frame_regs[op->cursor]))};
	if (!cursor->vector)
	{
		JET_DIE(&s, "%if/next!: cursor is exhausted");
	}
	JET_DIE(
		&s,
		"%if/next!: vector cursor index {} exceeds size {}",
		cursor->vector->cursor_indices[cursor->slot],
		cursor->vector->size());
}

struct VectorCursorAccess
{
	using Op = OP_itn1;
	using CursorType = VectorCursor;
	static constexpr int outputs = 1;
	static constexpr VmOp die = die_iter_vector_index;

	JET_ALWAYS_INLINE static IterResult next_fast(Op* op, Atom* frame_regs, VectorCursor* cursor)
	{
		if (!cursor->vector) [[unlikely]]
		{
			return IterResult::Invalid;
		}
		Vec& vector{*cursor->vector};
		size_t& cursor_index{vector.cursor_indices[cursor->slot]};
		size_t index{cursor_index};
		size_t size{vector.size()};
		if (index >= size) [[unlikely]]
		{
			return index == size ? IterResult::Exhausted : IterResult::Invalid;
		}
		cursor_index = index + 1;
		frame_regs[op->dst] = vector.data()[index];
		return IterResult::Yielded;
	}
};

struct VectorCursorAccess2
{
	using Op = OP_itn2;
	using CursorType = VectorCursor;
	static constexpr int outputs = 2;
	static constexpr VmOp die = die_iter_vector_index;

	JET_ALWAYS_INLINE static IterResult next_fast(Op* op, Atom* frame_regs, VectorCursor* cursor)
	{
		if (!cursor->vector) [[unlikely]]
		{
			return IterResult::Invalid;
		}
		Vec& vector{*cursor->vector};
		size_t& cursor_index{vector.cursor_indices[cursor->slot]};
		size_t index{cursor_index};
		size_t size{vector.size()};
		if (index >= size) [[unlikely]]
		{
			return index == size ? IterResult::Exhausted : IterResult::Invalid;
		}
		cursor_index = index + 1;
		frame_regs[op->dst0] = Atom::from_double(static_cast<double>(index));
		frame_regs[op->dst1] = vector.data()[index];
		return IterResult::Yielded;
	}
};

static const CursorOps vector_cursor_ops{
	op_iter_next_fast<VectorCursorAccess>,
	op_iter_next_fast<VectorCursorAccess2>};

static Cursor* make_vector_cursor(VmState& vm, Atom target)
{
	JET_DIE_UNLESS(
		&vm,
		is_type<jet::Type::StructType>(VectorCursor::type_atom),
		"vector cursor type is not initialized");
	StructType* type{unbox<StructType>(VectorCursor::type_atom)};
	void* mem{vm.gc.alloc(vm, sizeof(VectorCursor), jet_tag::struct_, type->destructor_id())};
	return new (mem) VectorCursor{type, target, &vector_cursor_ops};
}

struct HashSetCursorAccess
{
	using Op = OP_itn1;
	using CursorType = HashSetCursor;
	static constexpr int outputs = 1;
	static constexpr VmOp die = die_iter_exhausted;

	JET_ALWAYS_INLINE static IterResult next_fast(Op* op, Atom* frame_regs, HashSetCursor* cursor)
	{
		if (!cursor->table) [[unlikely]]
		{
			return IterResult::Invalid;
		}
		HashSet& set{*cursor->table};
		size_t& cursor_position{set.cursor_positions[cursor->slot]};
		size_t position{set.next_live(cursor_position)};
		if (position >= set.last) [[unlikely]]
		{
			return IterResult::Exhausted;
		}
		cursor_position = position + 1;
		frame_regs[op->dst] = set.entries[position - set.first].atom;
		return IterResult::Yielded;
	}
};

struct HashSetCursorAccess2
{
	using Op = OP_itn2;
	using CursorType = HashSetCursor;
	static constexpr int outputs = 2;
	static constexpr VmOp die = die_iter_exhausted;

	JET_ALWAYS_INLINE static IterResult next_fast(Op* op, Atom* frame_regs, HashSetCursor* cursor)
	{
		if (!cursor->table) [[unlikely]]
		{
			return IterResult::Invalid;
		}
		HashSet& set{*cursor->table};
		size_t& cursor_position{set.cursor_positions[cursor->slot]};
		size_t position{set.next_live(cursor_position)};
		if (position >= set.last) [[unlikely]]
		{
			return IterResult::Exhausted;
		}
		cursor_position = position + 1;
		Atom element{set.entries[position - set.first].atom};
		frame_regs[op->dst0] = element;
		frame_regs[op->dst1] = element;
		return IterResult::Yielded;
	}
};

static const CursorOps hashset_cursor_ops{
	op_iter_next_fast<HashSetCursorAccess>,
	op_iter_next_fast<HashSetCursorAccess2>};

Cursor* make_hashset_cursor(VmState& vm, Atom target)
{
	JET_DIE_UNLESS(
		&vm,
		is_type<jet::Type::StructType>(HashSetCursor::type_atom),
		"hashset cursor type is not initialized");
	StructType* type{unbox<StructType>(HashSetCursor::type_atom)};
	void* mem{vm.gc.alloc(vm, sizeof(HashSetCursor), jet_tag::struct_, type->destructor_id())};
	return new (mem) HashSetCursor{type, target, &hashset_cursor_ops};
}

struct HashMapCursorAccess
{
	using Op = OP_itn2;
	using CursorType = HashMapCursor;
	static constexpr int outputs = 2;
	static constexpr VmOp die = die_iter_exhausted;

	JET_ALWAYS_INLINE static IterResult next_fast(Op* op, Atom* frame_regs, HashMapCursor* cursor)
	{
		if (!cursor->table) [[unlikely]]
		{
			return IterResult::Invalid;
		}
		HashMap& map{*cursor->table};
		size_t& cursor_position{map.cursor_positions[cursor->slot]};
		size_t position{map.next_live(cursor_position)};
		if (position >= map.last) [[unlikely]]
		{
			return IterResult::Exhausted;
		}
		const HashMapEntry& entry{map.entries[position - map.first]};
		cursor_position = position + 1;
		frame_regs[op->dst0] = entry.key.atom;
		frame_regs[op->dst1] = entry.value;
		return IterResult::Yielded;
	}
};

struct HashMapCursorAccess1
{
	using Op = OP_itn1;
	using CursorType = HashMapCursor;
	static constexpr int outputs = 1;
	static constexpr VmOp die = die_iter_exhausted;

	JET_ALWAYS_INLINE static IterResult next_fast(Op* op, Atom* frame_regs, HashMapCursor* cursor)
	{
		if (!cursor->table) [[unlikely]]
		{
			return IterResult::Invalid;
		}
		HashMap& map{*cursor->table};
		size_t& cursor_position{map.cursor_positions[cursor->slot]};
		size_t position{map.next_live(cursor_position)};
		if (position >= map.last) [[unlikely]]
		{
			return IterResult::Exhausted;
		}
		const HashMapEntry& entry{map.entries[position - map.first]};
		cursor_position = position + 1;
		frame_regs[op->dst] = entry.value;
		return IterResult::Yielded;
	}
};

static const CursorOps hashmap_cursor_ops{
	op_iter_next_fast<HashMapCursorAccess1>,
	op_iter_next_fast<HashMapCursorAccess>};

Cursor* make_hashmap_cursor(VmState& vm, Atom target)
{
	JET_DIE_UNLESS(
		&vm,
		is_type<jet::Type::StructType>(HashMapCursor::type_atom),
		"hashmap cursor type is not initialized");
	StructType* type{unbox<StructType>(HashMapCursor::type_atom)};
	void* mem{vm.gc.alloc(vm, sizeof(HashMapCursor), jet_tag::struct_, type->destructor_id())};
	return new (mem) HashMapCursor{type, target, &hashmap_cursor_ops};
}

namespace
{
	struct ShapeTableInit
	{
		ShapeTableInit()
		{
			g_shape_by_tag[jet_tag::vector] = make_field_shape<ContainerAccess<Vec>>(vector_ref, make_vector_cursor);
			g_shape_by_tag[jet_tag::string] = make_field_shape<StringAccess>(string_ref, nullptr);
			g_shape_by_tag[jet_tag::bytevector] =
				make_field_shape<ContainerAccess<ByteVector>>(bytevector_u8_ref, nullptr);
		}
	} shape_table_init;
}

static constexpr auto& op_ldk = op_field_impl<FieldAccess::Load, field_addr::reg, FieldMiss::Die, OP_ldk>;
static constexpr auto& op_ldk0 = op_field_impl<FieldAccess::Load, field_addr::key_i0, FieldMiss::Die, OP_ldk0>;
static constexpr auto& op_ldkd0 = op_field_impl<FieldAccess::Load, field_addr::key_d0, FieldMiss::Die, OP_ldkd0>;
static constexpr auto& op_ldko0 = op_field_impl<FieldAccess::Load, field_addr::obj_i0, FieldMiss::Die, OP_ldko0>;
static constexpr auto& op_stk = op_field_impl<FieldAccess::Store, field_addr::reg, FieldMiss::Die, OP_stk>;
static constexpr auto& op_stkv0 = op_field_impl<FieldAccess::Store, field_addr::val_i0, FieldMiss::Die, OP_stkv0>;
static constexpr auto& op_stko0 = op_field_impl<FieldAccess::Store, field_addr::obj_i0, FieldMiss::Die, OP_stko0>;
static constexpr auto& op_ldki = op_field_impl<FieldAccess::Load, field_addr::imm, FieldMiss::Die, OP_ldki>;
static constexpr auto& op_ldkio0 = op_field_impl<FieldAccess::Load, field_addr::imm_obj_i0, FieldMiss::Die, OP_ldkio0>;
static constexpr auto& op_stki = op_field_impl<FieldAccess::Store, field_addr::imm, FieldMiss::Die, OP_stki>;
static constexpr auto& op_stkivd0 = op_field_impl<FieldAccess::Store, field_addr::imm_val_d0, FieldMiss::Die, OP_stkivd0>;
static constexpr auto& op_ldkm = op_field_impl<FieldAccess::Load, field_addr::reg, FieldMiss::Hole, OP_ldkm>;
static constexpr auto& op_ldkmi = op_field_impl<FieldAccess::Load, field_addr::imm, FieldMiss::Hole, OP_ldkmi>;
static constexpr auto& op_ldkd = op_field_impl<FieldAccess::Load, field_addr::reg, FieldMiss::Default, OP_ldkd>;
static constexpr auto& op_ldkdi = op_field_impl<FieldAccess::Load, field_addr::imm, FieldMiss::Default, OP_ldkdi>;

template <typename Op, int outputs>
JET_NOINLINE JET_PRESERVE_NONE static void op_iter_coro_slow(VM_OP_PARAMS)
{
	Op* op{reinterpret_cast<Op*>(pc)};
	Coro* coro{static_cast<Coro*>(unbox<Struct>(frame_regs[op->cursor]))};
	switch (coro->state)
	{
		case CoroState::Completed:
			coro->state = CoroState::Dead;
			pc += op_words<Op>() + op->size;
			DISPATCH();
		case CoroState::Running:
			if (coro->running_index < s.running.size() && s.running[coro->running_index] == coro)
			{
				JET_DIE(&s, "%if/next!: coroutine is already running");
			}
			// Abandoned by a crossing escape; membership can never hold again.
			coro->state = CoroState::Dead;
			[[fallthrough]];
		case CoroState::Dead:
			JET_MUSTTAIL return die_iter_exhausted(VM_OP_ARGS);
		case CoroState::Suspended:
			// Reached when the fast path found `running` full; grow off the fast path.
			if (!s.running.can_push())
			{
				s.running.grow();
			}
			JET_MUSTTAIL return op_iter_next_coro<Op, outputs>(VM_OP_ARGS);
	}
	JET_DIE(&s, "unreachable coroutine state");
}

template <typename Op, int outputs>
JET_PRESERVE_NONE static void op_iter_next_coro(VM_OP_PARAMS)
{
	Op* op{reinterpret_cast<Op*>(pc)};
	Atom value{frame_regs[op->cursor]};
	if (!value.tag_is<jet_tag::struct_>()
	    || op->dispatch_key != std::bit_cast<uint64_t>(unbox<Struct>(value)->type)) [[unlikely]]
	{
		JET_MUSTTAIL return op_iter_impl<Op, outputs>(VM_OP_ARGS);
	}
	Coro* coro{static_cast<Coro*>(unbox<Struct>(value))};
	if (coro->state != CoroState::Suspended || !s.running.can_push()) [[unlikely]]
	{
		JET_MUSTTAIL return op_iter_coro_slow<Op, outputs>(VM_OP_ARGS);
	}

	coro->state = CoroState::Running;
	coro->running_index = static_cast<uint32_t>(s.running.size());
	s.running.push_unchecked() = coro;
	if constexpr (outputs == 2)
	{
		frame_regs[op->dst0] = Atom{};
		coro->dst = op->dst1;
	}
	else
	{
		coro->dst = op->dst;
	}
	Code* next{pc + op_words<Op>()};
	coro->consequent_pc = next;
	frame->code = next;

	s.stack_top = stack_top;
	s.switch_stack(coro->stack);
	stack_base = s.stack_base;
	frame = &s.frames.back();
	frame_regs = stack_base + frame->base;
	stack_top = stack_base + frame->top;
	pc = frame->code;
	DISPATCH();
}

static constexpr auto& op_itn1 = op_iter_impl<OP_itn1, 1>;
static constexpr auto& op_itn2 = op_iter_impl<OP_itn2, 2>;

enum class RhsCheck : uint8_t
{
	Dynamic,
	TrustedNumber,
};

template <RhsCheck rhs_check>
JET_ALWAYS_INLINE static void check_number_operands(VmState& vm, Atom lhs, Atom rhs, const char* op_name)
{
	if constexpr (rhs_check == RhsCheck::TrustedNumber)
	{
		JET_DIE_UNLESS(&vm, is_type<jet::Type::Number>(lhs), "{}: expected numbers", op_name);
	}
	else
	{
		JET_DIE_UNLESS(
			&vm,
			is_type<jet::Type::Number>(lhs) && is_type<jet::Type::Number>(rhs),
			"{}: expected numbers",
			op_name);
	}
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom sub_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "-");
	return box(Number::from_sum(unbox<Number>(lhs) - unbox<Number>(rhs)));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom add_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "+");
	return box(Number::from_sum(unbox<Number>(lhs) + unbox<Number>(rhs)));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom mul_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "*");
	return box(Number::from_ieee(unbox<Number>(lhs) * unbox<Number>(rhs)));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom div_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "/");
	return box(Number::from_ieee(unbox<Number>(lhs) / unbox<Number>(rhs)));
}

[[noreturn]] JET_NOINLINE JET_COLD static void die_bitwise_operands(
	VmState& vm, Atom lhs, Atom rhs, const char* op_name)
{
	JET_DIE_UNLESS(
		&vm,
		is_type<jet::Type::Number>(lhs) && is_type<jet::Type::Number>(rhs),
		"{}: expected numbers",
		op_name);
	if (!std::isfinite(unbox<Number>(lhs)))
	{
		JET_DIE(&vm, "bitwise op requires a finite number, given {}", unbox<Number>(lhs));
	}
	JET_DIE(&vm, "bitwise op requires a finite number, given {}", unbox<Number>(rhs));
}

template <RhsCheck rhs_check>
JET_ALWAYS_INLINE static void check_bitwise_operands(
	VmState& vm, Atom lhs, Atom rhs, const char* op_name)
{
	bool ok{is_type<jet::Type::Number>(lhs) && std::isfinite(unbox<Number>(lhs))};
	if constexpr (rhs_check == RhsCheck::Dynamic)
	{
		ok = ok && is_type<jet::Type::Number>(rhs);
	}
	ok = ok && std::isfinite(unbox<Number>(rhs));
	if (!ok) [[unlikely]]
	{
		die_bitwise_operands(vm, lhs, rhs, op_name);
	}
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom ash_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_bitwise_operands<rhs_check>(vm, lhs, rhs, "arithmetic-shift");
	return box(Number::trusted(arithmetic_shift_unchecked(unbox<Number>(lhs), unbox<Number>(rhs))));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom band_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_bitwise_operands<rhs_check>(vm, lhs, rhs, "bitwise-and");
	return box(Number::trusted(bitwise_and_unchecked(unbox<Number>(lhs), unbox<Number>(rhs))));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom min_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "min");
	return unbox<Number>(rhs) < unbox<Number>(lhs) ? rhs : lhs;
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom max_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "max");
	return unbox<Number>(lhs) < unbox<Number>(rhs) ? rhs : lhs;
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom numeq_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "=");
	return box(lhs.bits == rhs.bits);
}

JET_ALWAYS_INLINE static Atom eq_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	return box(is_eq(lhs, rhs));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom lt_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "<");
	return box(unbox<Number>(lhs) < unbox<Number>(rhs));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom le_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, "<=");
	return box(unbox<Number>(lhs) <= unbox<Number>(rhs));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom gt_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, ">");
	return box(unbox<Number>(lhs) > unbox<Number>(rhs));
}

template <RhsCheck rhs_check = RhsCheck::Dynamic>
JET_ALWAYS_INLINE static Atom ge_atoms(VmState& vm, Atom lhs, Atom rhs)
{
	check_number_operands<rhs_check>(vm, lhs, rhs, ">=");
	return box(unbox<Number>(lhs) >= unbox<Number>(rhs));
}

JET_NOINLINE static VmOp resolve_callee(VmState& vm, Atom callee, size_t nargs, CallTail tail)
{
	if (is_type<jet::Type::Procedure>(callee))
	{
		Lambda* lambda{unbox<Lambda>(callee)};
		check_arity(vm, lambda->arity, nargs);
		return tail == CallTail::Yes ? &op_enter_lambda_fast<CallTail::Yes> : &op_enter_lambda_fast<CallTail::No>;
	}
	if (is_type<jet::Type::Primitive>(callee))
	{
		Prim* prim{unbox<Prim>(callee)};
		check_arity(vm, prim->arity, nargs);
		return prim->stub;
	}
	if (is_type<jet::Type::StructType>(callee))
	{
		StructType* type{unbox<StructType>(callee)};
		Arity arity{struct_arity(type)};
		check_arity(vm, arity, nargs);
		return type->ops().constructor;
	}
	if (!is_type<jet::Type::Struct>(callee)) [[unlikely]]
	{
		return &die_not_callable;
	}
	StructKind kind{unbox<Struct>(callee)->type->kind()};
	if (kind == StructKind::Escape)
	{
		check_arity(vm, exactly(1), nargs);
		return &op_enter_escape;
	}
	if (kind == StructKind::Yield)
	{
		check_arity(vm, exactly(1), nargs);
		return tail == CallTail::Yes ? &op_enter_yield<CallTail::Yes> : &op_enter_yield<CallTail::No>;
	}
	return &die_not_callable;
}

JET_PRESERVE_NONE static void op_mov(VM_OP_PARAMS)
{
	OP_mov* op{reinterpret_cast<OP_mov*>(pc)};
	pc += op_words<OP_mov>();
	i0 = frame_regs[op->src];
	frame_regs[op->dst] = i0;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_trunc(VM_OP_PARAMS)
{
	OP_trunc* operands{reinterpret_cast<OP_trunc*>(pc)};
	pc += op_words<OP_trunc>();
	Atom value{frame_regs[operands->src]};
	type_check<jet::Type::Number>(s, value);
	frame_regs[operands->dst] = truncate_number(value);
	DISPATCH();
}

JET_PRESERVE_NONE static void op_car(VM_OP_PARAMS)
{
	OP_car* operands{reinterpret_cast<OP_car*>(pc)};
	pc += op_words<OP_car>();
	Atom value{frame_regs[operands->src]};
	type_check<jet::Type::Pair>(s, value);
	i0 = unbox<Cons>(value)->car;
	frame_regs[operands->dst] = i0;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_cdr(VM_OP_PARAMS)
{
	OP_cdr* operands{reinterpret_cast<OP_cdr*>(pc)};
	pc += op_words<OP_cdr>();
	Atom value{frame_regs[operands->src]};
	type_check<jet::Type::Pair>(s, value);
	i0 = unbox<Cons>(value)->cdr;
	frame_regs[operands->dst] = i0;
	DISPATCH();
}

template <double (*op)(double), typename Instr, auto normalize = Number::from_ieee>
JET_PRESERVE_NONE static void op_unary(VM_OP_PARAMS)
{
	Instr* operands{reinterpret_cast<Instr*>(pc)};
	pc += op_words<Instr>();
	Atom value{frame_regs[operands->src]};
	type_check<jet::Type::Number>(s, value);
	frame_regs[operands->dst] = box(normalize(op(unbox<Number>(value))));
	DISPATCH();
}

static double square_number(double value)
{
	return value * value;
}

static constexpr auto& op_sqr = op_unary<square_number, OP_sqr>;
static constexpr auto& op_sqrt = op_unary<std::sqrt, OP_sqrt, Number::from_sum>;
static constexpr auto& op_floor = op_unary<std::floor, OP_floor>;
static constexpr auto& op_round = op_unary<std::round, OP_round>;
static constexpr auto& op_ceil = op_unary<std::ceil, OP_ceil>;

JET_PRESERVE_NONE static void op_mov2(VM_OP_PARAMS)
{
	OP_mov2* op{reinterpret_cast<OP_mov2*>(pc)};
	pc += op_words<OP_mov2>();
	frame_regs[op->dst0] = frame_regs[op->src0];
	frame_regs[op->dst1] = frame_regs[op->src1];
	DISPATCH();
}

JET_PRESERVE_NONE static void op_ldi(VM_OP_PARAMS)
{
	OP_ldi* op{reinterpret_cast<OP_ldi*>(pc)};
	pc += op_words<OP_ldi>();
	i0 = Atom::from_bits(op->imm);
	frame_regs[op->dst] = i0;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_ldc(VM_OP_PARAMS)
{
	OP_ldc* op{reinterpret_cast<OP_ldc*>(pc)};
	pc += op_words<OP_ldc>();
	i0 = frame->closure->captures[op->idx];
	frame_regs[op->dst] = i0;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_ldcb(VM_OP_PARAMS)
{
	OP_ldcb* op{reinterpret_cast<OP_ldcb*>(pc)};
	pc += op_words<OP_ldcb>();
	Slot* slot{unbox<Slot>(frame->closure->captures[op->idx])};
	i0 = slot->value;
	frame_regs[op->dst] = i0;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_stcb(VM_OP_PARAMS)
{
	OP_stcb* op{reinterpret_cast<OP_stcb*>(pc)};
	pc += op_words<OP_stcb>();
	Slot* slot{unbox<Slot>(frame->closure->captures[op->idx])};
	slot->value = frame_regs[op->src];
	slot->version = next_slot_version();
	DISPATCH();
}

JET_PRESERVE_NONE static void op_ldb(VM_OP_PARAMS)
{
	OP_ldb* op{reinterpret_cast<OP_ldb*>(pc)};
	pc += op_words<OP_ldb>();
	Slot* slot{unbox<Slot>(frame_regs[op->idx])};
	i0 = slot->value;
	frame_regs[op->dst] = i0;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_stb(VM_OP_PARAMS)
{
	OP_stb* op{reinterpret_cast<OP_stb*>(pc)};
	pc += op_words<OP_stb>();
	Slot* slot{unbox<Slot>(frame_regs[op->idx])};
	slot->value = frame_regs[op->src];
	slot->version = next_slot_version();
	DISPATCH();
}

JET_PRESERVE_NONE static void op_box(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	OP_box* op{reinterpret_cast<OP_box*>(pc)};
	pc += op_words<OP_box>();
	Atom prev{frame_regs[op->reg]};
	frame_regs[op->reg] = s.gc.alloc_tagged<Slot>(s, prev);
	DISPATCH();
}

JET_PRESERVE_NONE static void op_clo(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	OP_clo* op{reinterpret_cast<OP_clo*>(pc)};
	pc += op_words<OP_clo>();

	Lambda& tmpl{*unbox<Lambda>(Atom::from_bits(op->tmpl))};
	Atom la_atom{Lambda::alloc(s, tmpl.code, tmpl.arity, tmpl.n_locals, op->n_captures)};
	Lambda* lambda{unbox<Lambda>(la_atom)};
	OP_make_closure_capture* caps{reinterpret_cast<OP_make_closure_capture*>(pc)};
	pc += clo_capture_words(op->n_captures);
	for (uint16_t capture{0}; capture < op->n_captures; ++capture)
	{
		CaptureSource source{static_cast<CaptureSource>(caps[capture].src)};
		lambda->captures[capture] = source == CaptureSource::Local
		                              ? frame_regs[caps[capture].idx]
		                              : frame->closure->captures[caps[capture].idx];
	}
	frame_regs[op->dst] = la_atom;
	DISPATCH();
}

template <auto Op, typename Instr, bool WriteI0 = false>
JET_PRESERVE_NONE static void op_binop_rr_impl(VM_OP_PARAMS)
{
	auto* op{reinterpret_cast<Instr*>(pc)};
	pc += op_words<Instr>();
	if constexpr (WriteI0)
	{
		i0 = Op(s, frame_regs[op->a], frame_regs[op->b]);
		frame_regs[op->dst] = i0;
	}
	else
	{
		frame_regs[op->dst] = Op(s, frame_regs[op->a], frame_regs[op->b]);
	}
	DISPATCH();
}

template <auto Op, typename Instr>
JET_PRESERVE_NONE static void op_binop_ri0_impl(VM_OP_PARAMS)
{
	auto* op{reinterpret_cast<Instr*>(pc)};
	pc += op_words<Instr>();
	frame_regs[op->dst] = Op(s, frame_regs[op->a], i0);
	DISPATCH();
}

template <auto Op, typename Instr, bool WriteI0 = false>
JET_PRESERVE_NONE static void op_binop_ri_impl(VM_OP_PARAMS)
{
	auto* op{reinterpret_cast<Instr*>(pc)};
	pc += op_words<Instr>();
	if constexpr (WriteI0)
	{
		i0 = Op(s, frame_regs[op->a], Atom::from_bits(op->imm));
		frame_regs[op->dst] = i0;
	}
	else
	{
		frame_regs[op->dst] = Op(s, frame_regs[op->a], Atom::from_bits(op->imm));
	}
	DISPATCH();
}

template <ShiftDir dir>
JET_PRESERVE_NONE static void op_ashi_immediate(VM_OP_PARAMS)
{
	OP_ashi* operands{reinterpret_cast<OP_ashi*>(pc)};
	pc += op_words<OP_ashi>();
	Atom lhs{frame_regs[operands->a]};
	if (!is_type<jet::Type::Number>(lhs) || !std::isfinite(unbox<Number>(lhs))) [[unlikely]]
	{
		die_bitwise_operands(s, lhs, Atom::from_double(0.0), "arithmetic-shift");
	}
	double result{arithmetic_shift_immediate_unchecked<dir>(
		unbox<Number>(lhs), static_cast<uint32_t>(operands->imm))};
	frame_regs[operands->dst] = box(Number::trusted(result));
	DISPATCH();
}

static VmOp ashi_handler(ImmPrep direction)
{
	switch (direction)
	{
		case ImmPrep::ShiftLeft:
			return op_ashi_immediate<ShiftDir::Left>;
		case ImmPrep::ShiftRight:
			return op_ashi_immediate<ShiftDir::Right>;
		case ImmPrep::Dynamic:
			return op_binop_ri_impl<ash_atoms<RhsCheck::TrustedNumber>, OP_ashi>;
		default:
			JET_DIE(nullptr, "invalid shift direction {}", static_cast<uint8_t>(direction));
	}
}

JET_PRESERVE_NONE static void op_bandi_immediate(VM_OP_PARAMS)
{
	OP_bandi* operands{reinterpret_cast<OP_bandi*>(pc)};
	pc += op_words<OP_bandi>();
	Atom lhs{frame_regs[operands->a]};
	if (!is_type<jet::Type::Number>(lhs) || !std::isfinite(unbox<Number>(lhs))) [[unlikely]]
	{
		die_bitwise_operands(s, lhs, Atom::from_double(0.0), "bitwise-and");
	}
	double result{bitwise_and_immediate_unchecked(
		unbox<Number>(lhs), static_cast<int32_t>(static_cast<uint32_t>(operands->imm)))};
	frame_regs[operands->dst] = box(Number::trusted(result));
	DISPATCH();
}

static constexpr const char* unboxed_float_name(Opcode op)
{
	switch (op)
	{
		case Opcode::addf:
			return "+";
		case Opcode::subf:
			return "-";
		case Opcode::mulf:
			return "*";
		case Opcode::divf:
			return "/";
		case Opcode::ashf:
			return "arithmetic-shift";
		case Opcode::bandf:
			return "bitwise-and";
		case Opcode::minf:
			return "min";
		case Opcode::maxf:
			return "max";
		case Opcode::cmpf:
			return "=";
		case Opcode::ltf:
			return "<";
		case Opcode::lef:
			return "<=";
		case Opcode::gtf:
			return ">";
		case Opcode::gef:
			return ">=";
		default:
			JET_DIE(nullptr, "invalid unboxed float opcode {}", op);
	}
}

JET_ALWAYS_INLINE static double load_float_volatile(const volatile uint64_t* bits)
{
	uint64_t value{*bits};
	return std::bit_cast<double>(value);
}

JET_ALWAYS_INLINE static double canonicalize_nan(double value)
{
	if (value != value) [[unlikely]]
	{
		static constexpr uint64_t canonical_nan_bits{CANONICAL_NAN};
		return load_float_volatile(&canonical_nan_bits);
	}
	return Number::trusted(value).value;
}

template <Opcode op>
JET_ALWAYS_INLINE static void unboxed_float_check(VmState& vm, const Atom& value)
{
	if constexpr (unboxed_float_unary(op))
	{
		type_check<jet::Type::Number>(vm, value);
	}
	else
	{
		JET_DIE_UNLESS(
			&vm,
			is_type<jet::Type::Number>(value),
			"{}: expected numbers",
			unboxed_float_name(op));
	}
}

template <Opcode op, UnboxedFloatMode mode, ImmPrep imm_prep = ImmPrep::Dynamic>
JET_PRESERVE_NONE static void op_unboxed_float(VM_OP_PARAMS)
{
	static_assert(unboxed_float_valid(op, mode));
	struct AddressingMode
	{
		bool left_unboxed{};
		bool left_i0{};
		bool right_unboxed{};
		bool imm{};
		bool store{};
	};

	constexpr AddressingMode addressing{[]
	{
		switch (mode)
		{
			case UnboxedFloatMode::Start:
				return AddressingMode{};
			case UnboxedFloatMode::StartImm:
				return AddressingMode{.imm = true};
			case UnboxedFloatMode::StartI0:
				return AddressingMode{.left_i0 = true};
			case UnboxedFloatMode::StartI0Imm:
				return AddressingMode{.left_i0 = true, .imm = true};
			case UnboxedFloatMode::Left:
				return AddressingMode{.left_unboxed = true};
			case UnboxedFloatMode::Right:
				return AddressingMode{.right_unboxed = true};
			case UnboxedFloatMode::Imm:
				return AddressingMode{.left_unboxed = true, .imm = true};
			case UnboxedFloatMode::StoreLeft:
				return AddressingMode{.left_unboxed = true, .store = true};
			case UnboxedFloatMode::StoreRight:
				return AddressingMode{.right_unboxed = true, .store = true};
			case UnboxedFloatMode::StoreImm:
				return AddressingMode{.left_unboxed = true, .imm = true, .store = true};
			default:
				JET_DIE(nullptr, "invalid unboxed float mode {}", static_cast<uint8_t>(mode));
		}
	}()};

	constexpr bool prepared_imm{imm_prep != ImmPrep::Dynamic};
	constexpr bool is_bitwise{op == Opcode::ashf || op == Opcode::bandf};
	constexpr bool check_left{!addressing.left_unboxed};
	constexpr bool check_right{!addressing.right_unboxed && !unboxed_float_unary(op) && !addressing.imm};
	static_assert(!prepared_imm || addressing.imm);
	OP_unboxed_float* operands{reinterpret_cast<OP_unboxed_float*>(pc)};
	pc += op_words<OP_unboxed_float>();

	double left{unboxed_float};
	double right{unboxed_float};
	if constexpr (is_bitwise)
	{
		Atom lhs_atom{check_left ? (addressing.left_i0 ? i0 : frame_regs[operands->a]) : Atom::from_double(unboxed_float)};
		Atom rhs_atom{Atom::from_double(0.0)};
		if constexpr (!prepared_imm)
		{
			if constexpr (addressing.right_unboxed)
			{
				rhs_atom = Atom::from_double(unboxed_float);
			}
			else if constexpr (addressing.imm)
			{
				uint64_t rhs_bits{operands->b};
				rhs_atom = Atom::from_bits(rhs_bits);
			}
			else
			{
				rhs_atom = frame_regs[operands->b];
			}
		}

		bool ok{true};
		if constexpr (check_left)
		{
			ok = ok && is_type<jet::Type::Number>(lhs_atom);
		}
		if constexpr (check_right)
		{
			ok = ok && is_type<jet::Type::Number>(rhs_atom);
		}
		ok = ok && std::isfinite(unbox<Number>(lhs_atom));
		if constexpr (!prepared_imm)
		{
			ok = ok && std::isfinite(unbox<Number>(rhs_atom));
		}
		if (!ok) [[unlikely]]
		{
			die_bitwise_operands(s, lhs_atom, rhs_atom, unboxed_float_name(op));
		}
		left = unbox<Number>(lhs_atom);
		right = unbox<Number>(rhs_atom);
	}
	else
	{
		Atom lhs_atom{check_left ? (addressing.left_i0 ? i0 : frame_regs[operands->a]) : Atom{}};
		if constexpr (check_left && check_right)
		{
			JET_DIE_UNLESS(
				&s,
				is_type<jet::Type::Number>(lhs_atom)
					&& is_type<jet::Type::Number>(frame_regs[operands->b]),
				"{}: expected numbers",
				unboxed_float_name(op));
		}
		else if constexpr (check_left)
		{
			unboxed_float_check<op>(s, lhs_atom);
		}
		else if constexpr (check_right)
		{
			unboxed_float_check<op>(s, frame_regs[operands->b]);
		}

		if constexpr (!addressing.left_unboxed)
		{
			if constexpr (addressing.left_i0)
			{
				left = std::bit_cast<double>(i0.bits);
			}
			else
			{
				left = load_float_volatile(&frame_regs[operands->a].bits);
			}
		}
		if constexpr (!addressing.right_unboxed && !unboxed_float_unary(op) && !prepared_imm)
		{
			if constexpr (addressing.imm)
			{
				uint64_t rhs_bits{operands->b};
				right = std::bit_cast<double>(rhs_bits);
			}
			else
			{
				right = load_float_volatile(&frame_regs[operands->b].bits);
			}
		}
	}

	if constexpr (unboxed_float_kind(op) == UnboxedFloatKind::Comparison)
	{
		bool result;
		if constexpr (op == Opcode::cmpf)
		{
			result = std::bit_cast<uint64_t>(left) == std::bit_cast<uint64_t>(right);
		}
		else if constexpr (op == Opcode::ltf)
		{
			result = left < right;
		}
		else if constexpr (op == Opcode::lef)
		{
			result = left <= right;
		}
		else if constexpr (op == Opcode::gtf)
		{
			result = left > right;
		}
		else
		{
			result = left >= right;
		}
		i0 = box(result);
		frame_regs[operands->dst] = i0;
	}
	else
	{
		double result;
		if constexpr (op == Opcode::addf)
		{
			result = left + right;
		}
		else if constexpr (op == Opcode::subf)
		{
			result = left - right;
		}
		else if constexpr (op == Opcode::mulf)
		{
			result = left * right;
		}
		else if constexpr (op == Opcode::divf)
		{
			result = left / right;
		}
		else if constexpr (op == Opcode::ashf)
		{
			if constexpr (prepared_imm)
			{
				constexpr ShiftDir dir{imm_prep == ImmPrep::ShiftLeft ? ShiftDir::Left : ShiftDir::Right};
				result = arithmetic_shift_immediate_unchecked<dir>(
					left, static_cast<uint32_t>(operands->b));
			}
			else
			{
				result = arithmetic_shift_unchecked(left, right);
			}
		}
		else if constexpr (op == Opcode::bandf)
		{
			if constexpr (prepared_imm)
			{
				result = bitwise_and_immediate_unchecked(
					left, static_cast<int32_t>(static_cast<uint32_t>(operands->b)));
			}
			else
			{
				result = bitwise_and_unchecked(left, right);
			}
		}
		else if constexpr (op == Opcode::minf)
		{
			result = right < left ? right : left;
		}
		else if constexpr (op == Opcode::maxf)
		{
			result = left < right ? right : left;
		}
		else if constexpr (op == Opcode::truncf)
		{
			result = std::trunc(left);
		}
		else if constexpr (op == Opcode::sqrtf)
		{
			result = std::sqrt(left);
		}
		else if constexpr (op == Opcode::sqrf)
		{
			result = left * left;
		}
		else if constexpr (op == Opcode::floorf)
		{
			result = std::floor(left);
		}
		else if constexpr (op == Opcode::roundf)
		{
			result = std::round(left);
		}
		else
		{
			static_assert(op == Opcode::ceilf);
			result = std::ceil(left);
		}
		if constexpr (op == Opcode::mulf
		              || op == Opcode::divf
		              || (unboxed_float_unary(op) && op != Opcode::sqrtf))
		{
			if (result == 0.0) [[unlikely]]
			{
				result = 0.0;
			}
		}
		if constexpr (op == Opcode::ashf || op == Opcode::bandf)
		{
			// An int32 result converts exactly to a canonical double: no NaN or negative-zero fixup.
			unboxed_float = Number::trusted(result).value;
		}
		else if constexpr (op == Opcode::minf || op == Opcode::maxf)
		{
			unboxed_float = result;
		}
		else
		{
			unboxed_float = canonicalize_nan(result);
		}

		if constexpr (addressing.store)
		{
			frame_regs[operands->dst] = Atom::from_double(unboxed_float);
		}
	}
	DISPATCH();
}

template <Opcode op, ImmPrep imm_prep>
static VmOp prepared_float_immediate_handler(UnboxedFloatMode mode)
{
	switch (mode)
	{
		case UnboxedFloatMode::StartImm:
			return op_unboxed_float<op, UnboxedFloatMode::StartImm, imm_prep>;
		case UnboxedFloatMode::StartI0Imm:
			return op_unboxed_float<op, UnboxedFloatMode::StartI0Imm, imm_prep>;
		case UnboxedFloatMode::Imm:
			return op_unboxed_float<op, UnboxedFloatMode::Imm, imm_prep>;
		case UnboxedFloatMode::StoreImm:
			return op_unboxed_float<op, UnboxedFloatMode::StoreImm, imm_prep>;
		default:
			JET_DIE(nullptr, "invalid immediate float mode {}", static_cast<uint8_t>(mode));
	}
}

template <Opcode op, UnboxedFloatMode mode>
static VmOp unboxed_float_handler()
{
	if constexpr (unboxed_float_valid(op, mode))
	{
		return op_unboxed_float<op, mode>;
	}
	JET_DIE(nullptr, "invalid unboxed float mode {}", static_cast<uint8_t>(mode));
}

template <Opcode op>
static VmOp unboxed_float_handler(UnboxedFloatMode mode)
{
	switch (mode)
	{
		case UnboxedFloatMode::Start:
			return unboxed_float_handler<op, UnboxedFloatMode::Start>();
		case UnboxedFloatMode::StartImm:
			return unboxed_float_handler<op, UnboxedFloatMode::StartImm>();
		case UnboxedFloatMode::StartI0:
			return unboxed_float_handler<op, UnboxedFloatMode::StartI0>();
		case UnboxedFloatMode::StartI0Imm:
			return unboxed_float_handler<op, UnboxedFloatMode::StartI0Imm>();
		case UnboxedFloatMode::Left:
			return unboxed_float_handler<op, UnboxedFloatMode::Left>();
		case UnboxedFloatMode::Right:
			return unboxed_float_handler<op, UnboxedFloatMode::Right>();
		case UnboxedFloatMode::Imm:
			return unboxed_float_handler<op, UnboxedFloatMode::Imm>();
		case UnboxedFloatMode::StoreLeft:
			return unboxed_float_handler<op, UnboxedFloatMode::StoreLeft>();
		case UnboxedFloatMode::StoreRight:
			return unboxed_float_handler<op, UnboxedFloatMode::StoreRight>();
		case UnboxedFloatMode::StoreImm:
			return unboxed_float_handler<op, UnboxedFloatMode::StoreImm>();
	}
	JET_DIE(nullptr, "invalid unboxed float mode {}", static_cast<uint8_t>(mode));
}

static VmOp unboxed_float_handler(Opcode opcode, UnboxedFloatMode mode)
{
	switch (opcode)
	{
		case Opcode::addf:
			return unboxed_float_handler<Opcode::addf>(mode);
		case Opcode::subf:
			return unboxed_float_handler<Opcode::subf>(mode);
		case Opcode::mulf:
			return unboxed_float_handler<Opcode::mulf>(mode);
		case Opcode::divf:
			return unboxed_float_handler<Opcode::divf>(mode);
		case Opcode::ashf:
			return unboxed_float_handler<Opcode::ashf>(mode);
		case Opcode::bandf:
			return unboxed_float_handler<Opcode::bandf>(mode);
		case Opcode::minf:
			return unboxed_float_handler<Opcode::minf>(mode);
		case Opcode::maxf:
			return unboxed_float_handler<Opcode::maxf>(mode);
		case Opcode::truncf:
			return unboxed_float_handler<Opcode::truncf>(mode);
		case Opcode::sqrtf:
			return unboxed_float_handler<Opcode::sqrtf>(mode);
		case Opcode::sqrf:
			return unboxed_float_handler<Opcode::sqrf>(mode);
		case Opcode::floorf:
			return unboxed_float_handler<Opcode::floorf>(mode);
		case Opcode::roundf:
			return unboxed_float_handler<Opcode::roundf>(mode);
		case Opcode::ceilf:
			return unboxed_float_handler<Opcode::ceilf>(mode);
		case Opcode::cmpf:
			return unboxed_float_handler<Opcode::cmpf>(mode);
		case Opcode::ltf:
			return unboxed_float_handler<Opcode::ltf>(mode);
		case Opcode::lef:
			return unboxed_float_handler<Opcode::lef>(mode);
		case Opcode::gtf:
			return unboxed_float_handler<Opcode::gtf>(mode);
		case Opcode::gef:
			return unboxed_float_handler<Opcode::gef>(mode);
		default:
			JET_DIE(nullptr, "invalid unboxed float opcode {}", opcode);
	}
}

static constexpr auto& op_addf = op_unboxed_float<Opcode::addf, UnboxedFloatMode::Start>;
static constexpr auto& op_subf = op_unboxed_float<Opcode::subf, UnboxedFloatMode::Start>;
static constexpr auto& op_mulf = op_unboxed_float<Opcode::mulf, UnboxedFloatMode::Start>;
static constexpr auto& op_divf = op_unboxed_float<Opcode::divf, UnboxedFloatMode::Start>;
static constexpr auto& op_ashf = op_unboxed_float<Opcode::ashf, UnboxedFloatMode::Start>;
static constexpr auto& op_bandf = op_unboxed_float<Opcode::bandf, UnboxedFloatMode::Start>;
static constexpr auto& op_minf = op_unboxed_float<Opcode::minf, UnboxedFloatMode::Start>;
static constexpr auto& op_maxf = op_unboxed_float<Opcode::maxf, UnboxedFloatMode::Start>;
static constexpr auto& op_truncf = op_unboxed_float<Opcode::truncf, UnboxedFloatMode::Start>;
static constexpr auto& op_sqrtf = op_unboxed_float<Opcode::sqrtf, UnboxedFloatMode::Start>;
static constexpr auto& op_sqrf = op_unboxed_float<Opcode::sqrf, UnboxedFloatMode::Start>;
static constexpr auto& op_floorf = op_unboxed_float<Opcode::floorf, UnboxedFloatMode::Start>;
static constexpr auto& op_roundf = op_unboxed_float<Opcode::roundf, UnboxedFloatMode::Start>;
static constexpr auto& op_ceilf = op_unboxed_float<Opcode::ceilf, UnboxedFloatMode::Start>;
static constexpr auto& op_cmpf = op_unboxed_float<Opcode::cmpf, UnboxedFloatMode::StoreLeft>;
static constexpr auto& op_ltf = op_unboxed_float<Opcode::ltf, UnboxedFloatMode::StoreLeft>;
static constexpr auto& op_lef = op_unboxed_float<Opcode::lef, UnboxedFloatMode::StoreLeft>;
static constexpr auto& op_gtf = op_unboxed_float<Opcode::gtf, UnboxedFloatMode::StoreLeft>;
static constexpr auto& op_gef = op_unboxed_float<Opcode::gef, UnboxedFloatMode::StoreLeft>;

static constexpr auto& op_add = op_binop_rr_impl<add_atoms<RhsCheck::Dynamic>, OP_add>;
static constexpr auto& op_add0 = op_binop_ri0_impl<add_atoms<RhsCheck::Dynamic>, OP_add0>;
static constexpr auto& op_sub = op_binop_rr_impl<sub_atoms<RhsCheck::Dynamic>, OP_sub>;
static constexpr auto& op_mul = op_binop_rr_impl<mul_atoms<RhsCheck::Dynamic>, OP_mul>;
static constexpr auto& op_mul0 = op_binop_ri0_impl<mul_atoms<RhsCheck::Dynamic>, OP_mul0>;
static constexpr auto& op_div = op_binop_rr_impl<div_atoms<RhsCheck::Dynamic>, OP_div>;
static constexpr auto& op_ash = op_binop_rr_impl<ash_atoms<RhsCheck::Dynamic>, OP_ash>;
static constexpr auto& op_band = op_binop_rr_impl<band_atoms<RhsCheck::Dynamic>, OP_band>;
static constexpr auto& op_min = op_binop_rr_impl<min_atoms<RhsCheck::Dynamic>, OP_min>;
static constexpr auto& op_max = op_binop_rr_impl<max_atoms<RhsCheck::Dynamic>, OP_max>;
static constexpr auto& op_cmp = op_binop_rr_impl<numeq_atoms<RhsCheck::Dynamic>, OP_cmp, true>;
static constexpr auto& op_eq = op_binop_rr_impl<eq_atoms, OP_eq, true>;
static constexpr auto& op_lt = op_binop_rr_impl<lt_atoms<RhsCheck::Dynamic>, OP_lt, true>;
static constexpr auto& op_le = op_binop_rr_impl<le_atoms<RhsCheck::Dynamic>, OP_le, true>;
static constexpr auto& op_gt = op_binop_rr_impl<gt_atoms<RhsCheck::Dynamic>, OP_gt, true>;
static constexpr auto& op_ge = op_binop_rr_impl<ge_atoms<RhsCheck::Dynamic>, OP_ge, true>;
static constexpr auto& op_addi = op_binop_ri_impl<add_atoms<RhsCheck::TrustedNumber>, OP_addi>;
static constexpr auto& op_subi = op_binop_ri_impl<sub_atoms<RhsCheck::TrustedNumber>, OP_subi>;
static constexpr auto& op_muli = op_binop_ri_impl<mul_atoms<RhsCheck::TrustedNumber>, OP_muli>;
static constexpr auto& op_divi = op_binop_ri_impl<div_atoms<RhsCheck::TrustedNumber>, OP_divi>;
static constexpr auto& op_ashi = op_binop_ri_impl<ash_atoms<RhsCheck::TrustedNumber>, OP_ashi>;
static constexpr auto& op_bandi = op_binop_ri_impl<band_atoms<RhsCheck::TrustedNumber>, OP_bandi>;
static constexpr auto& op_mini = op_binop_ri_impl<min_atoms<RhsCheck::TrustedNumber>, OP_mini>;
static constexpr auto& op_maxi = op_binop_ri_impl<max_atoms<RhsCheck::TrustedNumber>, OP_maxi>;
static constexpr auto& op_cmpi = op_binop_ri_impl<numeq_atoms<RhsCheck::TrustedNumber>, OP_cmpi, true>;
static constexpr auto& op_eqi = op_binop_ri_impl<eq_atoms, OP_eqi, true>;
static constexpr auto& op_lti = op_binop_ri_impl<lt_atoms<RhsCheck::TrustedNumber>, OP_lti, true>;
static constexpr auto& op_lei = op_binop_ri_impl<le_atoms<RhsCheck::TrustedNumber>, OP_lei, true>;
static constexpr auto& op_gti = op_binop_ri_impl<gt_atoms<RhsCheck::TrustedNumber>, OP_gti, true>;
static constexpr auto& op_gei = op_binop_ri_impl<ge_atoms<RhsCheck::TrustedNumber>, OP_gei, true>;

enum class IfMode
{
	TestRegister,
	TestI0,
	CompareRegister,
	CompareConstant
};

template <typename Instr, auto Op, IfMode Mode>
JET_PRESERVE_NONE static void op_if_impl(VM_OP_PARAMS)
{
	Instr* op{reinterpret_cast<Instr*>(pc)};
	bool branch_taken;
	if constexpr (Mode == IfMode::TestRegister)
	{
		branch_taken = !is_true(frame_regs[op->src]);
	}
	else if constexpr (Mode == IfMode::TestI0)
	{
		branch_taken = !is_true(i0);
	}
	else
	{
		Atom rhs;
		if constexpr (Mode == IfMode::CompareConstant)
		{
			rhs = Atom::from_bits(op->imm);
		}
		else
		{
			rhs = frame_regs[op->b];
		}
		branch_taken = !is_true(Op(s, frame_regs[op->a], rhs));
	}
	pc += op_words<Instr>() + (branch_taken ? op->size : 0);
	DISPATCH();
}

static constexpr auto& op_bn = op_if_impl<OP_bn, nullptr, IfMode::TestRegister>;
static constexpr auto& op_bn0 = op_if_impl<OP_bn0, nullptr, IfMode::TestI0>;
static constexpr auto& op_bcmp = op_if_impl<OP_bcmp, numeq_atoms<RhsCheck::Dynamic>, IfMode::CompareRegister>;
static constexpr auto& op_beq = op_if_impl<OP_beq, eq_atoms, IfMode::CompareRegister>;
static constexpr auto& op_blt = op_if_impl<OP_blt, lt_atoms<RhsCheck::Dynamic>, IfMode::CompareRegister>;
static constexpr auto& op_ble = op_if_impl<OP_ble, le_atoms<RhsCheck::Dynamic>, IfMode::CompareRegister>;
static constexpr auto& op_bgt = op_if_impl<OP_bgt, gt_atoms<RhsCheck::Dynamic>, IfMode::CompareRegister>;
static constexpr auto& op_bge = op_if_impl<OP_bge, ge_atoms<RhsCheck::Dynamic>, IfMode::CompareRegister>;
static constexpr auto& op_bcmpi = op_if_impl<OP_bcmpi, numeq_atoms<RhsCheck::TrustedNumber>, IfMode::CompareConstant>;
static constexpr auto& op_beqi = op_if_impl<OP_beqi, eq_atoms, IfMode::CompareConstant>;
static constexpr auto& op_blti = op_if_impl<OP_blti, lt_atoms<RhsCheck::TrustedNumber>, IfMode::CompareConstant>;
static constexpr auto& op_blei = op_if_impl<OP_blei, le_atoms<RhsCheck::TrustedNumber>, IfMode::CompareConstant>;
static constexpr auto& op_bgti = op_if_impl<OP_bgti, gt_atoms<RhsCheck::TrustedNumber>, IfMode::CompareConstant>;
static constexpr auto& op_bgei = op_if_impl<OP_bgei, ge_atoms<RhsCheck::TrustedNumber>, IfMode::CompareConstant>;

JET_PRESERVE_NONE static void op_ret(VM_OP_PARAMS)
{
	OP_ret* op{reinterpret_cast<OP_ret*>(pc)};
	Atom retval{frame_regs[op->src]};
	Frame* prev{frame - 1};
	s.frames.pop();
	frame_regs[0] = retval;
	frame = prev;
	frame_regs = stack_base + prev->base;
	stack_top = stack_base + prev->top;
	pc = prev->code;
	DISPATCH();
}

void vm_exit(VmState& vm, int status)
{
#ifndef JET_PROFILE
	vm.~VmState();
#endif
	std::exit(status);
}

JET_PRESERVE_NONE static void op_hlt(VM_OP_PARAMS)
{
	s.stack_top = stack_top;
	vm_exit(s, 0);
}

JET_PRESERVE_NONE static void op_skp(VM_OP_PARAMS)
{
	OP_skp* op{reinterpret_cast<OP_skp*>(pc)};
	pc += op_words<OP_skp>() + op->size;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_unknown(VM_OP_PARAMS)
{
	JET_DIE(&s, "unknown opcode 0x{:02x}. it could be anything", pc[-1]);
}

JET_PRESERVE_NONE static void op_loc(VM_OP_PARAMS)
{
	JET_DIE(&s, "label pseudo-op reached the VM; LIR emit failed to strip it");
}

#define JET_CALL_WINDOW(w_, nargs_)																																				 \
	do																																																			 \
	{																																																				 \
		args = frame_regs + (w_);																																						 \
		stack_top = args + (nargs_);																																				 \
		frame->code = pc;																																										 \
	} while (0)

template <CallTail tail>
JET_PRESERVE_NONE static void op_call_impl(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	OP_c* op{reinterpret_cast<OP_c*>(pc)};
	pc += op_words<OP_c>();
	callee = frame_regs[op->callee];
	JET_CALL_WINDOW(op->w, op->nargs);
	JET_MUSTTAIL return op_call_slow<tail>(VM_OP_ARGS);
}

static constexpr auto& op_c = op_call_impl<CallTail::No>;
static constexpr auto& op_ct = op_call_impl<CallTail::Yes>;

JET_PRESERVE_NONE static void op_rst(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	OP_rst* op{reinterpret_cast<OP_rst*>(pc)};
	pc += op_words<OP_rst>();
	JET_DIE_UNLESS(&s, is_type<jet::Type::StructType>(Escape::type_atom), "escape type is not initialized");
	StructType* type{unbox<StructType>(Escape::type_atom)};
	void* mem{s.gc.alloc(s, sizeof(Escape), jet_tag::struct_, type->destructor_id())};
	uint32_t n_frames{static_cast<uint32_t>(s.frames.size())};
	uint16_t result_reg{static_cast<uint16_t>(op->w + 1)};
	Escape* escape{new (mem) Escape{type, pc, s.running.back(), s.host_token, n_frames, result_reg}};
	VmOp retx{dispatch_table[static_cast<int>(Opcode::retx)]};
	escape->retk_code[0] = std::bit_cast<uint64_t>(retx);
	OP_retx retx_op{escape};
	std::memcpy(escape->retk_code + OPCODE_WORDS, &retx_op, sizeof(retx_op));

	Atom* window{frame_regs + op->w};
	callee = window[1];
	Atom escape_atom{Atom::make_tagged(jet_tag::struct_, escape)};
	// window[0] is the escape's only root: the body's frame starts at window[1].
	window[0] = escape_atom;
	window[1] = escape_atom;
	args = window + 1;
	stack_top = args + 1;
	frame->code = escape->retk_code;
	JET_MUSTTAIL return op_call_slow<CallTail::No>(VM_OP_ARGS);
}

constexpr size_t CORO_STACK_CAPACITY = 2 * STACK_SLACK;

JET_PRESERVE_NONE static void op_coro(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	OP_coro* op{reinterpret_cast<OP_coro*>(pc)};
	pc += op_words<OP_coro>();
	JET_DIE_UNLESS(&s, is_type<jet::Type::StructType>(Coro::type_atom), "coroutine type is not initialized");

	Atom body{frame_regs[op->w + 1]};
	JET_DIE_UNLESS(&s, is_type<jet::Type::Procedure>(body), "let/coro body is not a lambda");
	Lambda* lambda{unbox<Lambda>(body)};
	JET_DIE_WHEN(
		&s,
		is_nary(lambda->arity) || lambda->arity.expected != 1,
		"let/coro body must take exactly the yield");

	StructType* coro_type{unbox<StructType>(Coro::type_atom)};
	void* coro_mem{s.gc.alloc(s, sizeof(Coro), jet_tag::struct_, coro_type->destructor_id())};
	Coro* coro{new (coro_mem) Coro{coro_type}};
	Atom coro_atom{Atom::make_tagged(jet_tag::struct_, coro)};
	// `window[0]` roots the coroutine across the yield allocation; `window[1]` is the result.
	frame_regs[op->w] = coro_atom;
	frame_regs[op->w + 1] = coro_atom;

	StructType* yield_type{unbox<StructType>(Yield::type_atom)};
	void* yield_mem{s.gc.alloc(s, sizeof(Yield), jet_tag::struct_, yield_type->destructor_id())};
	Yield* yield{new (yield_mem) Yield{yield_type, coro}};

	size_t capacity{CORO_STACK_CAPACITY};
	while (capacity < lambda->n_locals + STACK_SLACK)
	{
		capacity *= 2;
	}
	SavedStack& stack{coro->stack};
	stack.storage.reset(new Atom[capacity]);
	stack.base = stack.storage.get();
	stack.end = stack.base + capacity;
	stack.base[0] = Atom::make_tagged(jet_tag::struct_, yield);
	stack.top = stack.base + lambda->n_locals;
	stack.watermark = stack.top;
	stack.frames.push({g_retc_code, nullptr, 0, 1});
	stack.frames.push({lambda->code, lambda, 0, lambda->n_locals});
	DISPATCH();
}

JET_PRESERVE_NONE static void op_retr(VM_OP_PARAMS)
{
	Coro* coro{s.running.back()};
	Atom value{frame_regs[0]};
	s.running.pop();
	coro->state = CoroState::Completed;

	s.take_stack(coro->stack);
	stack_base = s.stack_base;
	frame = &s.frames.back();
	frame_regs = stack_base + frame->base;
	stack_top = stack_base + frame->top;
	frame_regs[coro->dst] = value;
	pc = coro->consequent_pc;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_reth(VM_OP_PARAMS)
{
	s.frames.pop();
	// Return through the musttail dispatch chain to jet_enter_vm.
}

JET_PRESERVE_NONE static void op_retn(VM_OP_PARAMS)
{
	Frame* prev{frame - 1};
	s.frames.pop();
	frame_regs[0] = Atom{};
	frame = prev;
	frame_regs = stack_base + prev->base;
	stack_top = stack_base + prev->top;
	pc = prev->code;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_retx(VM_OP_PARAMS)
{
	Escape* escape{static_cast<Escape*>(reinterpret_cast<OP_retx*>(pc)->escape)};
	frame->code = escape->resume_pc;
	pc = escape->resume_pc;
	DISPATCH();
}

JET_NOINLINE JET_PRESERVE_NONE static void op_call_self_tail_slow(VM_OP_PARAMS)
{
	OP_cst* op{reinterpret_cast<OP_cst*>(pc)};
	Lambda& lambda{*frame->closure};
	Atom* dst{frame_regs};
	Atom* src{frame_regs + op->w};
	size_t nargs{op->nargs};
	copy_atoms<4, CopyVariadic::Yes>(dst, src, nargs);
	pc = lambda.code;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_cst(VM_OP_PARAMS)
{
	if (OP_cst* op = reinterpret_cast<OP_cst*>(pc); op->w != 0)
	{
		JET_MUSTTAIL return op_call_self_tail_slow(VM_OP_ARGS);
	}
	pc = frame->closure->code;
	DISPATCH();
}

JET_PRESERVE_NONE static void op_app(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	OP_app* op{reinterpret_cast<OP_app*>(pc)};
	pc += op_words<OP_app>();
	callee = frame_regs[op->w];
	Atom args_list{frame_regs[op->w + 1]};
	args = frame_regs + op->w;
	// The bound must hold before any slot past the window is written; improper lists
	// die in `cdr` during the count.
	size_t nargs{0};
	for (Atom rest{args_list}; !is_type<jet::Type::EmptyList>(rest); rest = cdr(s, rest))
	{
		++nargs;
	}
	if (args + nargs > s.stack_watermark) [[unlikely]]
	{
		if (args + nargs > s.stack_end - STACK_SLACK) [[unlikely]]
		{
			size_t args_offset{static_cast<size_t>(args - stack_base)};
			grow_stack(s, args + nargs);
			stack_base = s.stack_base;
			frame_regs = stack_base + frame->base;
			args = stack_base + args_offset;
		}
		s.stack_watermark = args + nargs;
	}
	stack_top = list_to_args(s, args_list, args);
	frame->code = pc;
	JET_MUSTTAIL return op_call_slow<CallTail::No>(VM_OP_ARGS);
}

enum class CalleeKind
{
	Lambda,
	Stub
};

template <CallTail tail, class Ic>
static bool cache_lambda_entry(VmState& vm, Atom callee, Ic* op)
{
	if (!is_type<jet::Type::Procedure>(callee))
	{
		return false;
	}
	Lambda* lambda{unbox<Lambda>(callee)};
	if (is_nary(lambda->arity) || (tail == CallTail::Yes && op->nargs > FAST_ARGS))
	{
		return false;
	}
	op->ic_code = std::bit_cast<uint64_t>(lambda->code);
	op->ic_n_locals = lambda->n_locals;
	op->ic_epoch = vm.gc.epoch;
	return true;
}

template <int N, CallTail tail, CalleeKind kind, typename Instr>
JET_PRESERVE_NONE static void op_call_slot_impl(VM_OP_PARAMS);

template <int N, CallTail tail, typename Instr>
JET_NOINLINE JET_PRESERVE_NONE static void op_call_slot_slow(VM_OP_PARAMS)
{
	auto* op{reinterpret_cast<Instr*>(pc)};
	Slot* slot{unbox<Slot>(frame->closure->captures[op->upvalue_idx])};
	callee = slot->value;
	JET_PROFILE_CALL_MISS(op->ic_atom, callee);
	VmOp stub{resolve_callee(s, callee, op->nargs, tail)};
	op->ic_slot = std::bit_cast<uint64_t>(slot);
	op->ic_atom = callee.bits;
	op->ic_version = slot->version;
	VmOp fast{op_call_slot_impl<N, tail, CalleeKind::Lambda, Instr>};
	if (!cache_lambda_entry<tail>(s, callee, op))
	{
		op->ic_code = std::bit_cast<uint64_t>(stub);
		fast = op_call_slot_impl<N, tail, CalleeKind::Stub, Instr>;
	}
	*(reinterpret_cast<Code*>(op) - 1) = std::bit_cast<uint64_t>(fast);
	JET_MUSTTAIL return fast(VM_OP_ARGS);
}

template <int N, CallTail tail, CalleeKind kind, typename Instr>
JET_PRESERVE_NONE static void op_call_slot_impl(VM_OP_PARAMS)
{
	if constexpr (kind == CalleeKind::Stub)
	{
		JET_GC_CHECK();
	}
	auto* op{reinterpret_cast<Instr*>(pc)};
	if constexpr (kind == CalleeKind::Lambda)
	{
		if (op->ic_epoch != s.gc.epoch) [[unlikely]]
		{
			JET_MUSTTAIL return op_call_slot_slow<N, tail, Instr>(VM_OP_ARGS);
		}
	}

	Slot* slot{unbox<Slot>(frame->closure->captures[op->upvalue_idx])};
	if (op->ic_slot != std::bit_cast<uint64_t>(slot) || op->ic_version != slot->version)
	{
		if constexpr (kind == CalleeKind::Stub)
		{
			JET_MUSTTAIL return op_call_slot_slow<N, tail, Instr>(VM_OP_ARGS);
		}

		Atom current{slot->value};
		if (!is_type<jet::Type::Procedure>(current)) [[unlikely]]
		{
			JET_MUSTTAIL return op_call_slot_slow<N, tail, Instr>(VM_OP_ARGS);
		}
		if (op->ic_code != std::bit_cast<uint64_t>(unbox<Lambda>(current)->code)) [[unlikely]]
		{
			JET_MUSTTAIL return op_call_slot_slow<N, tail, Instr>(VM_OP_ARGS);
		}

		op->ic_slot = std::bit_cast<uint64_t>(slot);
		op->ic_version = slot->version;
		op->ic_atom = current.bits;
	}

	pc += op_words<Instr>();
	callee = Atom::from_bits(op->ic_atom);
	JET_CALL_WINDOW(op->w, op->nargs);
	if constexpr (kind == CalleeKind::Lambda)
	{
		JET_MUSTTAIL return op_enter_lambda_fast<tail, Instr>(VM_OP_ARGS);
	}
	uint64_t stub_bits{op->ic_code};
	JET_MUSTTAIL return std::bit_cast<VmOp>(stub_bits)(VM_OP_ARGS);
}

enum class CalleeSource
{
	Local,
	Upval
};

template <int N, CallTail tail, CalleeSource source, CalleeKind kind, typename Instr>
JET_PRESERVE_NONE static void op_call_atom_impl(VM_OP_PARAMS);

template <int N, CallTail tail, CalleeSource source, typename Instr>
JET_NOINLINE JET_PRESERVE_NONE static void op_call_atom_slow(VM_OP_PARAMS)
{
	auto* op{reinterpret_cast<Instr*>(pc)};
	if constexpr (source == CalleeSource::Local)
	{
		callee = frame_regs[op->idx];
	}
	else
	{
		callee = frame->closure->captures[op->idx];
	}
	JET_PROFILE_CALL_MISS(op->ic_atom, callee);
	VmOp stub{resolve_callee(s, callee, op->nargs, tail)};
	op->ic_atom = callee.bits;
	VmOp fast{op_call_atom_impl<N, tail, source, CalleeKind::Lambda, Instr>};
	if (!cache_lambda_entry<tail>(s, callee, op))
	{
		op->ic_code = std::bit_cast<uint64_t>(stub);
		fast = op_call_atom_impl<N, tail, source, CalleeKind::Stub, Instr>;
	}
	*(reinterpret_cast<Code*>(op) - 1) = std::bit_cast<uint64_t>(fast);
	JET_MUSTTAIL return fast(VM_OP_ARGS);
}

template <int N, CallTail tail, CalleeSource source, CalleeKind kind, typename Instr>
JET_PRESERVE_NONE static void op_call_atom_impl(VM_OP_PARAMS)
{
	if constexpr (kind == CalleeKind::Stub)
	{
		JET_GC_CHECK();
	}
	auto* op{reinterpret_cast<Instr*>(pc)};
	if constexpr (kind == CalleeKind::Lambda)
	{
		if (op->ic_epoch != s.gc.epoch) [[unlikely]]
		{
			JET_MUSTTAIL return op_call_atom_slow<N, tail, source, Instr>(VM_OP_ARGS);
		}
	}

	Atom current{Atom{}};
	if constexpr (source == CalleeSource::Local)
	{
		current = frame_regs[op->idx];
	}
	else
	{
		current = frame->closure->captures[op->idx];
	}

	if (op->ic_atom != current.bits)
	{
		if constexpr (kind == CalleeKind::Stub)
		{
			JET_MUSTTAIL return op_call_atom_slow<N, tail, source, Instr>(VM_OP_ARGS);
		}
		if (!is_type<jet::Type::Procedure>(current)) [[unlikely]]
		{
			JET_MUSTTAIL return op_call_atom_slow<N, tail, source, Instr>(VM_OP_ARGS);
		}
		if (op->ic_code != std::bit_cast<uint64_t>(unbox<Lambda>(current)->code)) [[unlikely]]
		{
			JET_MUSTTAIL return op_call_atom_slow<N, tail, source, Instr>(VM_OP_ARGS);
		}

		op->ic_atom = current.bits;
	}

	pc += op_words<Instr>();
	callee = current;
	JET_CALL_WINDOW(op->w, op->nargs);
	if constexpr (kind == CalleeKind::Lambda)
	{
		JET_MUSTTAIL return op_enter_lambda_fast<tail, Instr>(VM_OP_ARGS);
	}
	uint64_t stub_bits{op->ic_code};
	JET_MUSTTAIL return std::bit_cast<VmOp>(stub_bits)(VM_OP_ARGS);
}

JET_PRESERVE_NONE static void op_call_self_fast(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	OP_cs* op{reinterpret_cast<OP_cs*>(pc)};
	pc += op_words<OP_cs>();
	callee = Atom::make_tagged(jet_tag::procedure, frame->closure);
	JET_CALL_WINDOW(op->w, op->nargs);
	JET_MUSTTAIL return op_enter_lambda_fast<CallTail::No>(VM_OP_ARGS);
}

template <int N>
JET_NOINLINE JET_PRESERVE_NONE static void op_call_self_impl(VM_OP_PARAMS)
{
	JET_GC_CHECK();
	JET_PROFILE_MISS(0, 0);
	OP_cs* op{reinterpret_cast<OP_cs*>(pc)};
	frame->code = pc + op_words<OP_cs>();
	check_arity(s, frame->closure->arity, op->nargs);
	VmOp fast{op_call_self_fast};
	pc[-1] = std::bit_cast<uint64_t>(fast);
	pc += op_words<OP_cs>();
	callee = Atom::make_tagged(jet_tag::procedure, frame->closure);
	JET_CALL_WINDOW(op->w, op->nargs);
	JET_MUSTTAIL return op_enter_lambda_fast<CallTail::No>(VM_OP_ARGS);
}

#define X(name, n) \
	static constexpr auto& op_##name = \
		op_call_slot_impl<n, CallTail::No, CalleeKind::Stub, OP_##name>;
JET_REPLICATE(X, ccb)
#undef X

#define X(name, n) \
	static constexpr auto& op_##name = \
		op_call_slot_impl<n, CallTail::Yes, CalleeKind::Stub, OP_##name>;
JET_REPLICATE(X, ccbt)
#undef X

#define X(name, n) \
	static constexpr auto& op_##name = \
		op_call_atom_impl<n, CallTail::No, CalleeSource::Local, CalleeKind::Stub, OP_##name>;
JET_REPLICATE(X, cl)
#undef X

#define X(name, n) \
	static constexpr auto& op_##name = \
		op_call_atom_impl<n, CallTail::Yes, CalleeSource::Local, CalleeKind::Stub, OP_##name>;
JET_REPLICATE(X, clt)
#undef X

#define X(name, n) \
	static constexpr auto& op_##name = \
		op_call_atom_impl<n, CallTail::No, CalleeSource::Upval, CalleeKind::Stub, OP_##name>;
JET_REPLICATE(X, cc)
#undef X

#define X(name, n) \
	static constexpr auto& op_##name = \
		op_call_atom_impl<n, CallTail::Yes, CalleeSource::Upval, CalleeKind::Stub, OP_##name>;
JET_REPLICATE(X, cct)
#undef X

#define X(name, n) static constexpr auto& op_##name = op_call_self_impl<n>;
JET_REPLICATE(X, cs)
#undef X

[[noreturn]] void eval(
	VmState& vm,
	Frame& init_frame,
	Atom* constants,
	size_t n_constants,
	size_t initial_stack_size)
{
	JET_DIE_WHEN(
		&vm,
		initial_stack_size > STACK_CAPACITY - STACK_SLACK,
		"stack overflow: {} toplevel slots",
		initial_stack_size);

	vm.stack_base = vm.stack.get();
	vm.stack_end = vm.stack.get() + STACK_CAPACITY;
	vm.stack_top = vm.stack.get() + initial_stack_size;
	vm.stack_watermark = vm.stack_top;
	vm.constants = constants;
	vm.n_constants = n_constants;

	VmOp halt_handler{dispatch_table[static_cast<int>(Opcode::hlt)]};
	vm.halt_code[0] = std::bit_cast<uint64_t>(halt_handler);
	vm.frames.push({vm.halt_code, nullptr, 0, initial_stack_size});
	vm.frames.push(init_frame);

	JET_DIE_UNLESS(&vm, is_type<jet::Type::StructType>(Coro::type_atom), "coroutine type is not initialized");
	StructType* coro_type{unbox<StructType>(Coro::type_atom)};
	void* coro_mem{vm.gc.alloc(vm, sizeof(Coro), jet_tag::struct_, coro_type->destructor_id())};
	Coro* main_coro{new (coro_mem) Coro{coro_type}};
	main_coro->state = CoroState::Running;
	main_coro->running_index = 0;
	vm.running.push(main_coro);

	JET_PROFILE_BEGIN(vm);
	Frame* frame{&vm.frames.back()};
	Code* pc{frame->code};
	Atom* stack_top{vm.stack_top};
	VmOp handler{std::bit_cast<VmOp>(*pc++)};
	JET_PROFILE_OP(pc - 1);
	JET_TRACE_STEP(vm, frame, pc, stack_top);
	handler(vm, frame, pc, stack_top, Atom{}, nullptr, vm.stack_base, vm.stack_base + frame->base, Atom{}, 0.0);

	JET_DIE(&vm, "vm: halt returned to eval");
}

Atom jet_enter_vm(VmState& vm, Atom proc, Atom* args, size_t n_args)
{
	JET_PROFILE_HOST;
	Lambda* lambda{slow_unbox<Lambda>(vm, proc)};
	check_arity(vm, lambda->arity, n_args);

	size_t base{static_cast<size_t>(vm.stack_top - vm.stack_base)};
	JET_DIE_WHEN(&vm, vm.stack_top + n_args > vm.stack_end - STACK_SLACK, "jet_enter_vm: stack overflow");

	Atom* window{vm.stack_base + base};
	if (n_args != 0)
	{
		copy_atoms<4, CopyVariadic::Yes>(window, args, n_args);
	}
	vm.stack_top = window + n_args;

	uint64_t previous_host_token{vm.host_token};
	JET_DIE_WHEN(&vm, ++vm.next_host_token == 0, "jet_enter_vm: host token overflow");
	vm.host_token = vm.next_host_token;

	Frame& host_frame{vm.frames.push({g_return_to_host_code, nullptr, base, base + n_args})};
	op_enter_lambda_fast<CallTail::No>(vm, &host_frame, g_return_to_host_code, window + n_args, proc, window,
																		 vm.stack_base, window, Atom{}, 0.0);

	Atom result{vm.stack_base[base]};
	vm.stack_top = vm.stack_base + base;
	vm.host_token = previous_host_token;
	return result;
}

namespace
{
	struct DispatchInit
	{
		DispatchInit()
		{
			VmOp init[] = {
#include "opcode_handlers_gen.inc"
			};
			constexpr size_t n_init{sizeof(init) / sizeof(init[0])};
			static_assert(n_init == OPCODE_COUNT);
			for (size_t i{0}; i < n_init; ++i)
			{
				dispatch_table[i] = init[i];
			}
			for (size_t i{n_init}; i < 256; ++i)
			{
				dispatch_table[i] = op_unknown;
			}
			auto&& build_return_code = [](Code* buffer, Opcode opcode)
			{
				VmOp handler{dispatch_table[static_cast<int>(opcode)]};
				buffer[0] = std::bit_cast<uint64_t>(handler);
			};
			build_return_code(g_retc_code, Opcode::retr);
			build_return_code(g_retu_code, Opcode::retn);
			build_return_code(g_return_to_host_code, Opcode::reth);
		}
	} dispatch_init;
}
