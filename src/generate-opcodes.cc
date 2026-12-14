// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

// Opcode table generator. One declaration per emitted opcode; every trait is
// stated on the row itself. After parsing, one fixup pass resolves the three
// name references (i_of, float_of, fuses) into the base rows' metadata, and
// everything downstream (enum, operand structs, OpcodeInfo, handler and
// disassembly tables, pool-ref offsets) is a straight loop over the rows.

#include <cstdio>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

template <typename... Args>
static void print(std::format_string<Args...> fmt, Args&&... args)
{
	std::string text = std::format(fmt, std::forward<Args>(args)...);
	fwrite(text.data(), 1, text.size(), stdout);
}

struct Field
{
	std::string type;
	std::string name;
	size_t offset{}; // byte offset within the packed operand block
};

static Field u16(const char* name)
{
	return {"uint16_t", name};
}

static Field u32(const char* name)
{
	return {"uint32_t", name};
}

static Field u64(const char* name)
{
	return {"uint64_t", name};
}

static Field ptr(const char* name)
{
	return {"Struct*", name};
}

static size_t field_size(const std::string& type)
{
	if (type == "uint8_t")
	{
		return sizeof(uint8_t);
	}
	if (type == "uint16_t")
	{
		return sizeof(uint16_t);
	}
	if (type == "uint32_t")
	{
		return sizeof(uint32_t);
	}
	if (type == "uint64_t")
	{
		return sizeof(uint64_t);
	}
	if (type == "Struct*")
	{
		return sizeof(void*);
	}
	print("unknown field type {}", type);
	std::exit(1);
}

struct Gen;

struct Op
{
	std::string name;        // emitted name (replica-suffixed)
	std::string struct_name; // replica rows alias the struct of their base name
	std::vector<Field> fields;
	std::vector<Field> ic_fields;
	bool is_iform{false};
	std::string i_base;      // iform rows: base op name
	std::string float_base;  // unboxed-float rows: base op name
	std::string float_kind;  // unboxed-float rows only
	std::string fuses_target;
	bool is_if_cmp{false};
	bool is_call_shaped{false};
	bool writes_i0_flag{false};
	bool is_field_op{false};
	std::optional<size_t> pool_ref_index; // index into fields of the pool-ref operand
	size_t operand_size{};                // packed size of fields + ic
	int replica_count{1};   // >1: row expands into name0..name{n-1} sharing one struct
	std::string i_variant;                  // resolved op name (default: self)
	std::string unboxed_float_opcode{"std::nullopt"};
	std::string branch_fusion{"std::nullopt"};

	Op& args(Field field)
	{
		fields.push_back(std::move(field));
		return *this;
	}

	template <typename... Rest>
	Op& args(Field first, Rest... rest)
	{
		return args(std::move(first)).args(std::move(rest)...);
	}

	Op& ic(Field field)
	{
		ic_fields.push_back(std::move(field));
		return *this;
	}

	template <typename... Rest>
	Op& ic(Field first, Rest... rest)
	{
		return ic(std::move(first)).ic(std::move(rest)...);
	}

	// This row is the immediate-operand form of the base op named in i_base.
	Op& iform()
	{
		is_iform = true;
		return *this;
	}

	Op& i_of(const char* base)
	{
		i_base = base;
		return iform();
	}

	// This row is the unboxed-float form of the base op; it aliases the
	// hand-written OP_unboxed_float.
	Op& float_of(const char* base, const char* kind)
	{
		float_base = base;
		float_kind = kind;
		return *this;
	}

	Op& fuses(const char* target)
	{
		fuses_target = target;
		return *this;
	}

	// The named wire operand may hold a pool reference; load_program
	// substitutes the decoded atom.
	Op& pool_ref(const char* field_name)
	{
		for (size_t i = 0; i < fields.size(); ++i)
		{
			if (fields[i].name == field_name)
			{
				pool_ref_index = i;
				return *this;
			}
		}
		print("pool_ref: no field named {}", field_name);
		std::exit(1);
	}

	Op& if_cmp()
	{
		is_if_cmp = true;
		return *this;
	}

	Op& call_shaped()
	{
		is_call_shaped = true;
		return *this;
	}

	Op& writes_i0()
	{
		writes_i0_flag = true;
		return *this;
	}

	Op& field_op()
	{
		is_field_op = true;
		return *this;
	}

	// Marks the row to expand into name0..name{n-1} sharing one operand
	// struct; expansion happens after parsing (see Gen::expand_replicas).
	Op& replicas(int n)
	{
		replica_count = n;
		return *this;
	}
};

struct Gen
{
	std::vector<Op> ops;

	Op& op(const char* name)
	{
		Op o;
		o.name = name;
		ops.push_back(std::move(o));
		return ops.back();
	}

	Op& find(const std::string& name)
	{
		for (Op& o : ops)
		{
			if (o.name == name)
			{
				return o;
			}
		}
		print("no opcode named {}", name);
		std::exit(1);
	}

	void expand_replicas()
	{
		std::vector<Op> expanded;
		for (Op& o : ops)
		{
			if (o.replica_count <= 1)
			{
				expanded.push_back(std::move(o));
				continue;
			}
			for (int i = 0; i < o.replica_count; ++i)
			{
				Op replica = o;
				replica.name = o.name + std::to_string(i);
				replica.struct_name = o.name;
				expanded.push_back(std::move(replica));
			}
		}
		ops = std::move(expanded);
	}

	void fixup()
	{
		for (Op& o : ops)
		{
			o.i_variant = o.name;
			size_t offset = 0;
			for (Field& field : o.fields)
			{
				size_t align = field_size(field.type);
				offset = (offset + align - 1) & ~(align - 1);
				field.offset = offset;
				offset += align;
			}
			for (Field& field : o.ic_fields)
			{
				size_t align = field_size(field.type);
				offset = (offset + align - 1) & ~(align - 1);
				field.offset = offset;
				offset += align;
			}
			o.operand_size = offset == 0 ? 0 : (offset + 7) & ~size_t{7};
		}
		for (Op& o : ops)
		{
			if (!o.i_base.empty())
			{
				find(o.i_base).i_variant = o.name;
			}
			if (!o.float_base.empty())
			{
				Op& base = find(o.float_base);
				base.unboxed_float_opcode = std::format("Opcode::{}", o.name);
				o.unboxed_float_opcode = base.unboxed_float_opcode;
			}
			if (!o.fuses_target.empty())
			{
				find(o.fuses_target);
				o.branch_fusion = std::format("Opcode::{}", o.fuses_target);
			}
		}
		// iform rows inherit their base's float variant, if it has one.
		for (Op& o : ops)
		{
			if (!o.i_base.empty())
			{
				o.unboxed_float_opcode = find(o.i_base).unboxed_float_opcode;
			}
		}
	}
};

static void print_enum(const Gen& gen)
{
	print("enum class Opcode : uint8_t\n{{\n");
	for (const Op& o : gen.ops)
	{
		print("\t{},\n", o.name);
	}
	print("}};\n\nconstexpr int OPCODE_COUNT = {};\n\n", gen.ops.size());
}

static void print_fields(const Op& o)
{
	for (const Field& field : o.fields)
	{
		print("\t{} {};\n", field.type, field.name);
	}
	for (const Field& field : o.ic_fields)
	{
		print("\t{} {};\n", field.type, field.name);
	}
}

static void print_struct_def(const std::string& name, const Op& o)
{
	bool empty = o.fields.empty() && o.ic_fields.empty();
	if (empty)
	{
		print("struct OP_{} {{\n}};\n", name);
	}
	else
	{
		print("struct alignas(8) OP_{} {{\n", name);
		print_fields(o);
		print("}};\nstatic_assert(sizeof(OP_{}) == {});\n", name, o.operand_size);
	}
}

static void print_structs(const Gen& gen)
{
	for (const Op& o : gen.ops)
	{
		if (!o.float_base.empty())
		{
			print("using OP_{} = OP_unboxed_float;\n", o.name);
			continue;
		}
		if (o.struct_name.empty())
		{
			print_struct_def(o.name, o);
			continue;
		}
		// Replica rows share their base name's struct.
		if (o.name == o.struct_name + "0")
		{
			print_struct_def(o.struct_name, o);
		}
		print("using OP_{} = OP_{};\n", o.name, o.struct_name);
	}
	print("\n");
}

static void print_info(const Gen& gen)
{
	print("struct OpcodeInfo\n{{\n");
	print("\tconst char* name;\n");
	print("\tbool is_if_cmp;\n");
	print("\tbool is_call_shaped;\n");
	print("\tbool is_iform;\n");
	print("\tbool writes_i0;\n");
	print("\tbool is_field_op;\n");
	print("\tOpcode i_variant;\n");
	print("\tstd::optional<Opcode> unboxed_float_opcode;\n");
	print("\tstd::optional<Opcode> branch_fusion;\n");
	print("\tsize_t operand_words;\n");
	print("\tUnboxedFloatKind unboxed_float_kind;\n");
	print("}};\n\nconstexpr OpcodeInfo OPCODE_INFO[]{{\n");
	for (const Op& o : gen.ops)
	{
		std::string words_expr = o.float_base.empty()
		                    ? std::to_string(o.operand_size / 8)
		                    : "sizeof(OP_unboxed_float) / 8";
		print(
			"\t{{\"{}\", {}, {}, {}, {}, {}, Opcode::{}, {}, {}, {}, UnboxedFloatKind::{}}},\n",
			o.name,
			o.is_if_cmp,
			o.is_call_shaped,
			o.is_iform,
			o.writes_i0_flag,
			o.is_field_op,
			o.i_variant,
			o.unboxed_float_opcode,
			o.branch_fusion,
			words_expr,
			o.float_kind.empty() ? "None" : o.float_kind);
	}
	print("}};\n\nconstexpr uint8_t OPCODE_POOL_REF_WORD[]{{\n");
	for (const Op& o : gen.ops)
	{
		unsigned word = 255;
		if (o.pool_ref_index)
		{
			size_t off = o.fields[*o.pool_ref_index].offset;
			if (off % 8 != 0)
			{
				print("pool_ref field {} of {} is not 8-byte aligned (offset {})\n",
				      o.fields[*o.pool_ref_index].name, o.name, off);
				std::exit(1);
			}
			word = static_cast<unsigned>(off / 8);
		}
		print("\t{},\n", word);
	}
	print("}};\n\n");
}

static void print_handlers(const Gen& gen)
{
	for (const Op& o : gen.ops)
	{
		print("\top_{},\n", o.name);
	}
}

static void print_disasm(const Gen& gen)
{
	for (const Op& o : gen.ops)
	{
		print("\tdisasm_fields<OP_{}>,\n", o.name);
	}
}

int main(int argc, char* argv[])
{
	Gen gen;

	gen.op("hlt");
	gen.op("skp").args(u32("size"));
	gen.op("loc");
	gen.op("mov").writes_i0().args(u16("dst"), u16("src"));
	gen.op("mov2").args(u16("dst0"), u16("src0"), u16("dst1"), u16("src1"));
	gen.op("ldi").writes_i0().args(u16("dst"), u64("imm")).pool_ref("imm");
	gen.op("ldc").writes_i0().args(u16("dst"), u16("idx"));
	gen.op("ldcb").writes_i0().args(u16("dst"), u16("idx"));
	gen.op("stcb").args(u16("idx"), u16("src"));
	gen.op("ldb").writes_i0().args(u16("dst"), u16("idx"));
	gen.op("stb").args(u16("idx"), u16("src"));
	gen.op("box").args(u16("reg"));
	gen.op("clo").args(u16("dst"), u16("n_captures"), u64("tmpl")).pool_ref("tmpl");

	gen.op("add").args(u16("dst"), u16("a"), u16("b"));
	gen.op("add0").args(u16("dst"), u16("a"));
	gen.op("addi").args(u16("dst"), u16("a"), u64("imm")).i_of("add");
	gen.op("addf").float_of("add", "Binary");
	gen.op("sub").args(u16("dst"), u16("a"), u16("b"));
	gen.op("subi").args(u16("dst"), u16("a"), u64("imm")).i_of("sub");
	gen.op("subf").float_of("sub", "Binary");
	gen.op("mul").args(u16("dst"), u16("a"), u16("b"));
	gen.op("mul0").args(u16("dst"), u16("a"));
	gen.op("muli").args(u16("dst"), u16("a"), u64("imm")).i_of("mul");
	gen.op("mulf").float_of("mul", "Binary");
	gen.op("div").args(u16("dst"), u16("a"), u16("b"));
	gen.op("divi").args(u16("dst"), u16("a"), u64("imm")).i_of("div");
	gen.op("divf").float_of("div", "Binary");

	gen.op("cmp").writes_i0().args(u16("dst"), u16("a"), u16("b")).fuses("bcmp");
	gen.op("cmpi").writes_i0().args(u16("dst"), u16("a"), u64("imm")).i_of("cmp").fuses("bcmpi");
	gen.op("cmpf").writes_i0().float_of("cmp", "Comparison");
	gen.op("eq").writes_i0().args(u16("dst"), u16("a"), u16("b")).fuses("beq");
	gen.op("eqi").writes_i0().args(u16("dst"), u16("a"), u64("imm")).i_of("eq").pool_ref("imm").fuses("beqi");
	gen.op("lt").writes_i0().args(u16("dst"), u16("a"), u16("b")).fuses("blt");
	gen.op("lti").writes_i0().args(u16("dst"), u16("a"), u64("imm")).i_of("lt").fuses("blti");
	gen.op("ltf").writes_i0().float_of("lt", "Comparison");
	gen.op("le").writes_i0().args(u16("dst"), u16("a"), u16("b")).fuses("ble");
	gen.op("lei").writes_i0().args(u16("dst"), u16("a"), u64("imm")).i_of("le").fuses("blei");
	gen.op("lef").writes_i0().float_of("le", "Comparison");
	gen.op("gt").writes_i0().args(u16("dst"), u16("a"), u16("b")).fuses("bgt");
	gen.op("gti").writes_i0().args(u16("dst"), u16("a"), u64("imm")).i_of("gt").fuses("bgti");
	gen.op("gtf").writes_i0().float_of("gt", "Comparison");
	gen.op("ge").writes_i0().args(u16("dst"), u16("a"), u16("b")).fuses("bge");
	gen.op("gei").writes_i0().args(u16("dst"), u16("a"), u64("imm")).i_of("ge").fuses("bgei");
	gen.op("gef").writes_i0().float_of("ge", "Comparison");

	gen.op("bn").args(u16("src"), u32("size"));
	gen.op("bn0").args(u32("size"));
	gen.op("bcmp").if_cmp().args(u16("a"), u16("b"), u32("size"));
	gen.op("bcmpi").if_cmp().args(u16("a"), u32("size"), u64("imm")).i_of("bcmp");
	gen.op("beq").if_cmp().args(u16("a"), u16("b"), u32("size"));
	gen.op("beqi").if_cmp().args(u16("a"), u32("size"), u64("imm")).i_of("beq").pool_ref("imm");
	gen.op("blt").if_cmp().args(u16("a"), u16("b"), u32("size"));
	gen.op("blti").if_cmp().args(u16("a"), u32("size"), u64("imm")).i_of("blt");
	gen.op("ble").if_cmp().args(u16("a"), u16("b"), u32("size"));
	gen.op("blei").if_cmp().args(u16("a"), u32("size"), u64("imm")).i_of("ble");
	gen.op("bgt").if_cmp().args(u16("a"), u16("b"), u32("size"));
	gen.op("bgti").if_cmp().args(u16("a"), u32("size"), u64("imm")).i_of("bgt");
	gen.op("bge").if_cmp().args(u16("a"), u16("b"), u32("size"));
	gen.op("bgei").if_cmp().args(u16("a"), u32("size"), u64("imm")).i_of("bge");

	gen.op("ret").args(u16("src"));
	gen.op("c").call_shaped().args(u16("w"), u16("callee"), u16("nargs"));
	gen.op("ct").args(u16("w"), u16("callee"), u16("nargs"));
	gen.op("cst").call_shaped().args(u16("w"), u16("nargs"));
	gen.op("cs").call_shaped().args(u16("w"), u16("nargs")).replicas(4);
	gen.op("app").args(u16("w"));
	gen.op("itn1").args(u16("cursor"), u16("dst"), u32("size")).ic(u64("dispatch_key"));
	gen.op("itn2").args(u16("cursor"), u16("dst0"), u16("dst1"), u32("size")).ic(u64("dispatch_key"));
	gen.op("cl").call_shaped()
		.args(u16("w"), u16("idx"), u16("nargs"))
		.ic(u16("ic_n_locals"), u32("ic_epoch"), u64("ic_atom"), u64("ic_code"))
		.replicas(4);
	gen.op("clt")
		.args(u16("w"), u16("idx"), u16("nargs"))
		.ic(u16("ic_n_locals"), u32("ic_epoch"), u64("ic_atom"), u64("ic_code"))
		.replicas(4);
	gen.op("cc").call_shaped()
		.args(u16("w"), u16("idx"), u16("nargs"))
		.ic(u16("ic_n_locals"), u32("ic_epoch"), u64("ic_atom"), u64("ic_code"))
		.replicas(4);
	gen.op("cct")
		.args(u16("w"), u16("idx"), u16("nargs"))
		.ic(u16("ic_n_locals"), u32("ic_epoch"), u64("ic_atom"), u64("ic_code"))
		.replicas(4);
	gen.op("ccb").call_shaped()
		.args(u16("w"), u16("upvalue_idx"), u16("nargs"))
		.ic(u16("ic_n_locals"), u32("ic_epoch"), u64("ic_slot"), u64("ic_atom"), u64("ic_code"), u64("ic_version"))
		.replicas(4);
	gen.op("ccbt")
		.args(u16("w"), u16("upvalue_idx"), u16("nargs"))
		.ic(u16("ic_n_locals"), u32("ic_epoch"), u64("ic_slot"), u64("ic_atom"), u64("ic_code"), u64("ic_version"))
		.replicas(4);
	gen.op("ldk").field_op().writes_i0().args(u16("dst"), u16("obj"), u16("key"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldk0").field_op().writes_i0().args(u16("dst"), u16("obj"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldkd0").field_op().writes_i0().args(u16("dst"), u16("obj"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldko0").field_op().writes_i0().args(u16("dst"), u16("key"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldkm").field_op().writes_i0().args(u16("dst"), u16("obj"), u16("key"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldki").field_op().writes_i0().args(u16("dst"), u16("obj"), u64("key")).i_of("ldk").pool_ref("key")
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldkio0").field_op().writes_i0().args(u16("dst"), u64("key")).pool_ref("key")
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldkmi").field_op().writes_i0().args(u16("dst"), u16("obj"), u64("key")).i_of("ldkm").pool_ref("key")
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("stk").field_op().args(u16("obj"), u16("key"), u16("val"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("stkv0").field_op().args(u16("obj"), u16("key"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("stko0").field_op().args(u16("key"), u16("val"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("stki").field_op().args(u16("obj"), u16("val"), u64("key")).i_of("stk").pool_ref("key")
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("stkivd0").field_op().args(u16("obj"), u64("key")).pool_ref("key")
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldkd").field_op().writes_i0().args(u16("dst"), u16("obj"), u16("key"), u16("dfl"))
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));
	gen.op("ldkdi").field_op().writes_i0().args(u16("dst"), u16("obj"), u16("dfl"), u64("key")).i_of("ldkd").pool_ref("key")
		.ic(u64("dispatch_key"), u64("cached_index"), u64("cached_key"));

	gen.op("rst").call_shaped().args(u16("w"));
	gen.op("retx").args(ptr("escape"));
	gen.op("coro").call_shaped().args(u16("w"));
	gen.op("retr");
	gen.op("retn");
	gen.op("reth");

	gen.op("trunc").args(u16("dst"), u16("src"));
	gen.op("truncf").float_of("trunc", "Unary");
	gen.op("sqrt").args(u16("dst"), u16("src"));
	gen.op("sqrtf").float_of("sqrt", "Unary");
	gen.op("sqr").args(u16("dst"), u16("src"));
	gen.op("sqrf").float_of("sqr", "Unary");
	gen.op("floor").args(u16("dst"), u16("src"));
	gen.op("floorf").float_of("floor", "Unary");
	gen.op("round").args(u16("dst"), u16("src"));
	gen.op("roundf").float_of("round", "Unary");
	gen.op("ceil").args(u16("dst"), u16("src"));
	gen.op("ceilf").float_of("ceil", "Unary");

	gen.op("min").args(u16("dst"), u16("a"), u16("b"));
	gen.op("mini").args(u16("dst"), u16("a"), u64("imm")).i_of("min");
	gen.op("minf").float_of("min", "Binary");
	gen.op("max").args(u16("dst"), u16("a"), u16("b"));
	gen.op("maxi").args(u16("dst"), u16("a"), u64("imm")).i_of("max");
	gen.op("maxf").float_of("max", "Binary");

	gen.op("ash").args(u16("dst"), u16("a"), u16("b"));
	gen.op("ashi").args(u16("dst"), u16("a"), u64("imm")).i_of("ash");
	gen.op("ashf").float_of("ash", "Binary");

	gen.op("band").args(u16("dst"), u16("a"), u16("b"));
	gen.op("bandi").args(u16("dst"), u16("a"), u64("imm")).i_of("band");
	gen.op("bandf").float_of("band", "Binary");

	gen.op("car").writes_i0().args(u16("dst"), u16("src"));
	gen.op("cdr").writes_i0().args(u16("dst"), u16("src"));

	gen.expand_replicas();
	gen.fixup();

	if (argc == 2 && std::string_view{argv[1]} == "handlers")
	{
		print_handlers(gen);
	}
	else if (argc == 2 && std::string_view{argv[1]} == "disasm")
	{
		print_disasm(gen);
	}
	else
	{
		print_enum(gen);
		print_structs(gen);
		print_info(gen);
	}

	return 0;
}
