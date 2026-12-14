// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "debug.h"

#include "opcodes.h"
#include "runtime.h"
#include "vm.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#ifdef JET_PROFILE
#  include <bit>
#  include <chrono>
#  include <cmath>
#  include <cstdlib>
#endif

const char* opcode_name(uint8_t op);

#ifdef JET_PROFILE

Profile g_profile;

static VmState* profile_vm;

static void profile_print(const VmState& state);

void profile_begin(VmState& vm)
{
	JET_DIE_WHEN(&vm, profile_vm != nullptr, "profiler VM already registered");
	profile_vm = &vm;
	int result{std::atexit([]
		{
			profile_print(*profile_vm);
			profile_vm->~VmState();
		})};
	JET_DIE_WHEN(&vm, result != 0, "cannot register profiler exit handler");
	g_profile.begin();
}

static_assert(std::atomic<uint64_t*>::is_always_lock_free);
static_assert(std::atomic_ref<uint64_t>::is_always_lock_free);
static_assert(std::atomic_ref<uint64_t>::required_alignment <= alignof(uint64_t));

Profile::~Profile()
{
	stop();
}

void Profile::sample()
{
	uint64_t* samples{active.load(std::memory_order_acquire)};
	if (samples != nullptr)
	{
		std::atomic_ref<uint64_t>{*samples}.fetch_add(1, std::memory_order_relaxed);
	}
}

void Profile::begin()
{
	JET_DIE_WHEN(nullptr, sampler.joinable(), "profiler already running");
	start_ns = profile_wall_ns();
	select(&host_samples);
	sampler = std::jthread{[this](std::stop_token stop)
		{
			while (!stop.stop_requested())
			{
				std::this_thread::sleep_for(std::chrono::milliseconds{1});
				if (!stop.stop_requested())
				{
					sample();
				}
			}
		}};
}

void Profile::stop()
{
	sampler.request_stop();
	if (sampler.joinable())
	{
		sampler.join();
	}
	select(nullptr);
}

void Profile::reset()
{
	bool running{sampler.joinable()};
	uint64_t* samples{active.load(std::memory_order_relaxed)};
	// The sampler may already have loaded a counter address. Join it before clearing counters.
	stop();
	std::fill_n(op_counts, std::size(op_counts), 0);
	std::fill_n(op_samples, std::size(op_samples), 0);
	std::fill_n(ic_misses, std::size(ic_misses), 0);
	for (auto& row : pair_after)
	{
		std::fill_n(row, std::size(row), 0);
	}
	for (auto& receivers : fields)
	{
		for (FieldProfile& field : receivers)
		{
			field = {};
		}
	}
	// Keep addresses and cache-classification metadata stable for primitives and suspended host entries.
	for (SiteProfile& site : sites)
	{
		site.work = {};
		site.misses = {};
	}
	for (PrimitiveProfile& primitive : primitives)
	{
		primitive.work = {};
	}
	lambda_calls = 0;
	prim_calls = 0;
	gc_collections = 0;
	gc_samples = 0;
	host_samples = 0;
	entry_samples = 0;
	gc_pauses = {};
	host_calls = {};
	context = {};
	++generation;
	start_ns = profile_wall_ns();
	if (running)
	{
		begin();
	}
	select(samples);
}

Profile::GcTimer::GcTimer(Profile& profile)
	: profile{profile}, start{profile_wall_ns()}, generation{profile.generation},
	samples{profile.active.load(std::memory_order_relaxed)}
{
	profile.select(&profile.gc_samples);
}

Profile::GcTimer::~GcTimer()
{
	uint64_t measured_start{generation == profile.generation ? start : profile.start_ns};
	profile.gc_pauses.add(profile_wall_ns() - measured_start);
	profile.select(samples);
}

Profile::HostTimer::HostTimer(Profile& profile)
	: profile{profile}, start{profile_wall_ns()}, generation{profile.generation}, context{profile.context},
	samples{profile.active.load(std::memory_order_relaxed)}
{
	profile.context = {};
	profile.select(&profile.entry_samples);
}

Profile::HostTimer::~HostTimer()
{
	// A callback can reset the profile: exclude the old interval and do not revive its opcode context.
	uint64_t measured_start{generation == profile.generation ? start : profile.start_ns};
	profile.host_calls.add(profile_wall_ns() - measured_start);
	profile.context = generation == profile.generation ? context : ProfileContext{};
	profile.select(samples);
}

void ProfileDurations::add(uint64_t ns)
{
	unsigned width{static_cast<unsigned>(std::bit_width(ns))};
	unsigned shift{width > 5 ? width - 5 : 0};
	++buckets[shift * 16 + (ns >> shift)];
	++count;
	total += ns;
	minimum = std::min(minimum, ns);
	maximum = std::max(maximum, ns);
}

uint64_t ProfileDurations::quantile(double fraction) const
{
	uint64_t rank{std::max<uint64_t>(1, static_cast<uint64_t>(std::ceil(fraction * count)))};
	uint64_t seen{0};
	for (size_t index = 0; index < std::size(buckets); ++index)
	{
		seen += buckets[index];
		if (seen >= rank)
		{
			unsigned shift{index < 32 ? 0 : static_cast<unsigned>(index / 16 - 1)};
			uint64_t lower{index < 32 ? index : uint64_t{16 + index % 16} << shift};
			return std::min(maximum, lower | ((uint64_t{1} << shift) - 1));
		}
	}
	return maximum;
}

FieldReceiver profile_field_receiver(Atom object)
{
	switch (object.type())
	{
		case jet::Type::Vector:
			return FieldReceiver::Vector;
		case jet::Type::String:
			return FieldReceiver::String;
		case jet::Type::ByteVector:
			return FieldReceiver::Bytevector;
		case jet::Type::Struct:
			switch (unbox<Struct>(object)->type->kind())
			{
				case StructKind::Scheme:
					return FieldReceiver::SchemeStruct;
				case StructKind::Tuple:
					return FieldReceiver::Tuple;
				case StructKind::HashSet:
					return FieldReceiver::HashSet;
				case StructKind::HashMap:
					return FieldReceiver::HashMap;
				case StructKind::Cursor:
					return FieldReceiver::Cursor;
				case StructKind::Escape:
				case StructKind::Coro:
				case StructKind::Yield:
					return FieldReceiver::Other;
			}
		default:
			return FieldReceiver::Other;
	}
}

void Profile::bind(std::string_view name, Atom atom)
{
	if (is_type<jet::Type::Primitive>(atom))
	{
		PrimitiveProfile& primitive{*unbox<Prim>(atom)->profile};
		if (primitive.name == "<primitive>")
		{
			primitive.name = name;
		}
	}
}

void Profile::prepare(const VmState& state, const Code* code, size_t n_words)
{
	stop();
	code_begin = code;
	code_words = n_words;
	site_index.assign(n_words, 0);
	sites.clear();
	for (auto&& [owner, debug] : state.debug.code)
	{
		for (size_t offset = 0; offset < debug.code_size;)
		{
			const Code* instruction{owner + offset};
			uint8_t op{static_cast<uint8_t>(*instruction)};
			size_t index{static_cast<size_t>(instruction - code)};
			JET_DIE_WHEN(nullptr, sites.size() >= UINT32_MAX, "too many profile sites");
			site_index[index] = static_cast<uint32_t>(sites.size());
			sites.push_back({owner, offset, op});
			offset += opcode_step(op, instruction + OPCODE_WORDS);
		}
	}
}

void Profile::op_trampoline(const Code* instruction)
{
	uint8_t op{vm_trampoline_opcode(profile_vm, instruction)};
	if (context.linked)
	{
		++pair_after[context.op][op];
	}
	++op_counts[op];
	context = {.op = op, .linked = true};
	select(&op_samples[op]);
}

static std::string profile_location(const VmState& state, const Code* owner, size_t offset)
{
	const LambdaDebug& debug{state.debug.code.at(owner)};
	const LambdaDebug::Line* line{debug.find_line(offset)};
	std::string location{"<no source>"};
	if (line != nullptr && line->file < state.debug.files.size())
	{
		location = state.debug.files[line->file] + ":" + std::to_string(line->line);
	}
	std::string name{debug.name};
	if (name.empty())
	{
		name = owner == state.toplevel_code ? "<toplevel>" : "<lambda>";
	}
	size_t address{static_cast<size_t>(owner - g_profile.code_begin)};
	return location + " " + name + "@" + std::to_string(address) + "+" + std::to_string(offset);
}

static void print_sites(const VmState& state)
{
	std::vector<const SiteProfile*> sites;
	for (const SiteProfile& site : g_profile.sites)
	{
		if (site.misses.total() != 0)
		{
			sites.push_back(&site);
		}
	}
	std::sort(sites.begin(), sites.end(), [](const SiteProfile* first, const SiteProfile* second)
	{
		return first->misses.total() > second->misses.total();
	});
	print(stderr, "\nIC misses by instruction (top 25 by misses):\n");
	print(stderr, " same-code: different closure; changed: different code or non-lambda callee\n");
	print(stderr, " {:<8} {:>12} {:>12} {:>7} {:>12} {:>12} {:>12} {:>12} {}\n", "opcode", "executions",
	      "misses", "miss%", "first-fill", "same-code", "changed", "invalidated", "site");
	size_t shown{std::min<size_t>(sites.size(), 25)};
	for (size_t index = 0; index < shown; ++index)
	{
		const SiteProfile& site{*sites[index]};
		const IcMisses& misses{site.misses};
		double percent{site.work.count ? 100.0 * misses.total() / site.work.count : 0.0};
		print(stderr, " {:<8} {:12} {:12} {:6.2f}% {:12} {:12} {:12} {:12} {}\n", opcode_name(site.op),
		      site.work.count, misses.total(), percent, misses.first, misses.same_code,
		      misses.changed, misses.invalidated, profile_location(state, site.owner, site.offset));
	}
}

static void print_work(const VmState& state, uint64_t total_samples)
{
	auto&& percent = [total_samples](uint64_t samples)
	{
		return total_samples ? 100.0 * samples / total_samples : 0.0;
	};
	struct Function
	{
		const Code* owner;
		WorkProfile work;
	};
	std::unordered_map<const Code*, Function> functions;
	std::vector<const SiteProfile*> sites;
	for (const SiteProfile& site : g_profile.sites)
	{
		if (site.work.count == 0)
		{
			continue;
		}
		sites.push_back(&site);
		Function& function{functions[site.owner]};
		function.owner = site.owner;
		function.work.count += site.work.count;
		function.work.samples += site.work.samples;
	}
	std::vector<Function> ordered;
	for (auto&& [owner, function] : functions)
	{
		ordered.push_back(function);
	}
	std::sort(ordered.begin(), ordered.end(), [](const Function& first, const Function& second)
	{
		return first.work.samples > second.work.samples;
	});
	print(stderr, "\nfunction samples (top 25; primitives and gc excluded):\n");
	print(stderr, " {:>12} {:>12} {:>7} {}\n", "dispatches", "samples", "wall%", "site");
	for (size_t index = 0; index < std::min<size_t>(ordered.size(), 25); ++index)
	{
		const Function& function{ordered[index]};
		print(stderr, " {:12} {:12} {:6.2f}% {}\n", function.work.count, function.work.samples,
		      percent(function.work.samples), profile_location(state, function.owner, 0));
	}
	std::sort(sites.begin(), sites.end(), [](const SiteProfile* first, const SiteProfile* second)
	{
		return first->work.samples > second->work.samples;
	});
	print(stderr, "\ninstruction samples (top 25; primitives and gc excluded):\n");
	print(stderr, " {:<8} {:>12} {:>12} {:>7} {}\n", "opcode", "dispatches", "samples", "wall%", "site");
	for (size_t index = 0; index < std::min<size_t>(sites.size(), 25); ++index)
	{
		const SiteProfile& site{*sites[index]};
		print(stderr, " {:<8} {:12} {:12} {:6.2f}% {}\n", opcode_name(site.op), site.work.count,
		      site.work.samples, percent(site.work.samples),
		      profile_location(state, site.owner, site.offset));
	}

	std::vector<const PrimitiveProfile*> primitives;
	for (const PrimitiveProfile& primitive : g_profile.primitives)
	{
		// A primitive entered before a reset may still receive samples after it.
		if (primitive.work.count != 0 || primitive.work.samples != 0)
		{
			primitives.push_back(&primitive);
		}
	}
	std::sort(primitives.begin(), primitives.end(), [](const PrimitiveProfile* first,
	                                                   const PrimitiveProfile* second)
	{
		return first->work.samples > second->work.samples;
	});
	print(stderr, "\nprimitive samples (nested VM calls and gc excluded):\n");
	print(stderr, " host primitives include time between callbacks\n");
	print(stderr, " {:>12} {:>12} {:>7} {}\n", "calls", "samples", "wall%", "primitive");
	for (const PrimitiveProfile* primitive : primitives)
	{
		print(stderr, " {:12} {:12} {:6.2f}% {}\n", primitive->work.count,
		      primitive->work.samples, percent(primitive->work.samples), primitive->name);
	}
}

static void print_durations(const char* name, const ProfileDurations& durations)
{
	if (durations.count == 0)
	{
		return;
	}
	auto&& upper = [&durations](double fraction)
	{
		return std::ceil(durations.quantile(fraction) / 1e3) / 1e3;
	};
	print(stderr, "\n{}: {} calls, {:.3f} ms total\n", name, durations.count, durations.total / 1e6);
	print(stderr, " min {:.3f}  p50<={:.3f}  p90<={:.3f}  p99<={:.3f}  max {:.3f}  (ms)\n",
	      durations.minimum / 1e6, upper(0.50), upper(0.90), upper(0.99), durations.maximum / 1e6);
	print(stderr, " quantile upper bounds have at most 6.25% bucket error\n");
}

static void print_fields()
{
	constexpr const char* field_receivers[] = {
		"vector", "string", "bytevector", "scheme", "tuple", "hashset", "hashmap", "cursor", "other",
	};
	print(stderr, "\nfield IC outcomes:\n");
	print(stderr, " {:<8} {:<9} {:>12} {:>12} {:>12} {:>12} {:>12}\n", "opcode", "receiver", "total",
	      "hit/hit", "hit/key-miss", "recv-miss/hit", "both-miss");
	for (int op = 0; op < OPCODE_COUNT; ++op)
	{
		if (!OPCODE_INFO[op].is_field_op)
		{
			continue;
		}
		for (size_t receiver = 0; receiver < static_cast<size_t>(FieldReceiver::Count); ++receiver)
		{
			const FieldProfile& field = g_profile.fields[op][receiver];
			if (field.count == 0)
			{
				continue;
			}
			print(stderr, " {:<8} {:<9} {:12}", opcode_name(op), field_receivers[receiver], field.count);
			for (uint64_t count : field.outcome_counts)
			{
				print(stderr, " {:12}", count);
			}
			std::fputc('\n', stderr);
		}
	}

}

static void print_pairs(uint64_t total_ops)
{
	struct Pair
	{
		int prev;
		int curr;
		uint64_t count;
	};
	std::vector<Pair> pairs;
	pairs.reserve(256);
	for (int previous = 0; previous < 256; ++previous)
	{
		for (int current = 0; current < 256; ++current)
		{
			if (uint64_t count = g_profile.pair_after[previous][current]; count > 0)
			{
				pairs.push_back({previous, current, count});
			}
		}
	}
	size_t shown{pairs.size() < 30 ? pairs.size() : 30};
	std::sort(pairs.begin(), pairs.end(), [](const Pair& first, const Pair& second)
	{
		return first.count > second.count;
	});
	print(stderr, "\ntop dispatched pairs by count (prev -> curr):\n");
	for (size_t index = 0; index < shown; ++index)
	{
		double percent{total_ops ? 100.0 * pairs[index].count / total_ops : 0.0};
		print(stderr, " {:<14} -> {:<14} {:12} {:5.1f}%\n", opcode_name(pairs[index].prev),
		      opcode_name(pairs[index].curr), pairs[index].count, percent);
	}
}

static void profile_print(const VmState& state)
{
	uint64_t end_ns{profile_wall_ns()};
	g_profile.stop();
	if (g_profile.start_ns == 0)
	{
		return;
	}
	uint64_t elapsed_ns{end_ns - g_profile.start_ns};
	g_profile.start_ns = 0;

	uint64_t total_ops{0};
	for (int index = 0; index < 256; ++index)
	{
		total_ops += g_profile.op_counts[index];
	}

	uint64_t samples[256];
	std::copy(std::begin(g_profile.op_samples), std::end(g_profile.op_samples), samples);
	for (const SiteProfile& site : g_profile.sites)
	{
		samples[site.op] += site.work.samples;
	}
	uint64_t primitive_samples{0};
	for (const PrimitiveProfile& primitive : g_profile.primitives)
	{
		primitive_samples += primitive.work.samples;
	}
	uint64_t total_samples{primitive_samples + g_profile.gc_samples + g_profile.host_samples
		                   + g_profile.entry_samples};
	for (uint64_t count : samples)
	{
		total_samples += count;
	}

	print(stderr, "\n--- JET_PROFILE ---\n");
	print(stderr, "opcodes dispatched: {}\n", total_ops);
	print(stderr, " lambda calls: {}\n", g_profile.lambda_calls);
	print(stderr, " primitive calls: {}\n", g_profile.prim_calls);
	print(stderr, " gc collections: {}\n", g_profile.gc_collections);
	print(stderr, " wall time: {:.3f} ms\n", elapsed_ns / 1e6);
	print(stderr, " wall samples: {} (1 ms target interval; scheduling can delay samples)\n", total_samples);
	print(stderr, " counts are exact; sample shares are estimates and include profiler overhead\n");
	print(stderr, " unsampled work has unknown time; periodic work can bias sampling\n");
	print(stderr, " sites use function@bytecode-offset+instruction-offset\n");
	print(stderr, "\nopcode histogram (sorted by count):\n");

	int order[256];
	for (int index = 0; index < 256; ++index)
	{
		order[index] = index;
	}
	std::sort(order, order + 256, [](int first, int second)
	{
		return g_profile.op_counts[first] > g_profile.op_counts[second];
	});

	for (int index = 0; index < 256; ++index)
	{
		uint64_t count{g_profile.op_counts[order[index]]};
		if (count == 0)
		{
			break;
		}
		double percent{total_ops ? 100.0 * count / total_ops : 0.0};
		print(stderr, " {:<14} {:12} {:5.1f}%\n", opcode_name(order[index]), count, percent);
	}

	std::sort(order, order + 256, [&samples](int first, int second)
	{
		return samples[first] > samples[second];
	});
	print(stderr, "\nopcode samples (primitives and gc excluded):\n");
	print(stderr, " {:<14} {:>12} {:>7}\n", "opcode", "samples", "wall%");
	auto&& print_samples = [total_samples](const char* name, uint64_t count)
	{
		double percent{total_samples ? 100.0 * count / total_samples : 0.0};
		print(stderr, " {:<14} {:12} {:6.2f}%\n", name, count, percent);
	};
	for (int op : order)
	{
		if (samples[op] != 0)
		{
			print_samples(opcode_name(op), samples[op]);
		}
	}
	print_samples("(primitives)", primitive_samples);
	print_samples("(gc)", g_profile.gc_samples);
	print_samples("(host)", g_profile.host_samples);
	print_samples("(VM entry)", g_profile.entry_samples);
	print_durations("gc pauses", g_profile.gc_pauses);

	uint64_t total_ic_misses{0};
	for (int index = 0; index < 256; ++index)
	{
		total_ic_misses += g_profile.ic_misses[index];
	}
	if (total_ic_misses > 0)
	{
		std::sort(order, order + 256, [](int first, int second)
		{
			return g_profile.ic_misses[first] > g_profile.ic_misses[second];
		});

		print(stderr, "\nIC misses (sorted by miss count):\n");
		print(stderr, " {:<14} {:>12} {:>12} {:>7}\n", "opcode", "total", "misses", "miss%");
		for (int index = 0; index < 256; ++index)
		{
			int op{order[index]};
			uint64_t misses{g_profile.ic_misses[op]};
			if (misses == 0)
			{
				break;
			}
			uint64_t total{g_profile.op_counts[op]};
			double miss_pct{total ? 100.0 * misses / total : 0.0};
			print(stderr, " {:<14} {:12} {:12} {:6.2f}%\n", opcode_name(op), total, misses, miss_pct);
		}

		print_sites(state);
	}

	print_work(state, total_samples);
	print_durations("host-to-VM calls", g_profile.host_calls);
	if (g_profile.host_calls.count != 0)
	{
		print(stderr, " callback durations include gc; nested calls overlap\n");
	}
	print_fields();
	print_pairs(total_ops);
}
#endif

const char* opcode_name(uint8_t op)
{
	return op < OPCODE_COUNT ? OPCODE_INFO[op].name : "?unknown";
}

template <typename Instr>
void disasm_fields(FILE* out, Code* operands)
{
	const Instr* op{reinterpret_cast<const Instr*>(operands)};
#define FIELD(name) if constexpr (requires { op->name; }) { print(out, " " #name "={}", op->name); }
	FIELD(dst)
	FIELD(dst0)
	FIELD(dst1)
	FIELD(src)
	FIELD(src0)
	FIELD(src1)
	FIELD(reg)
	FIELD(a)
	FIELD(b)
	FIELD(w)
	FIELD(callee)
	FIELD(idx)
	FIELD(upvalue_idx)
	FIELD(nargs)
	FIELD(pool_idx)
	if constexpr (requires { op->tmpl; })
	{
		print(out, " tmpl={:#x}", op->tmpl);
	}
	FIELD(n_captures)
	FIELD(cursor)
	FIELD(obj)
	FIELD(key)
	FIELD(val)
	FIELD(dfl)
	FIELD(size)
	if constexpr (requires { op->imm; })
	{
		print(out, " imm={:#x}", op->imm);
	}
	if constexpr (requires { op->mode; })
	{
		print(out, " mode={}", static_cast<uint8_t>(op->mode));
	}
#undef FIELD
}

void disasm_args(FILE* out, uint8_t tag, Code* operands)
{
	using Disasm = void (*)(FILE*, Code*);
	static constexpr Disasm disasm[]{
#include "opcode_disasm_gen.inc"
	};
	static_assert(sizeof(disasm) / sizeof(disasm[0]) == OPCODE_COUNT);
	JET_DIE_UNLESS(nullptr, tag < OPCODE_COUNT, "unknown opcode {}", tag);
	disasm[tag](out, operands);
}

#ifdef JET_TRACE

bool g_trace_enabled = false;

void trace_step(VmState& s, Frame*, Code* pc, Atom* stack_top)
{
	auto&& brief = [&s](Atom a) -> std::string
	{
		std::string result;
		write_to(s, a, result);
		for (size_t i = 0; i < result.size(); ++i)
		{
			if (result[i] == '\n' || result[i] == '\r' || result[i] == '\t')
			{
				result[i] = ' ';
			}
		}
		constexpr size_t MAX_LEN = 24;
		if (result.size() > MAX_LEN)
		{
			result.resize(MAX_LEN);
			result += "...";
		}
		return result;
	};
	const Code* inst{pc - 1};
	std::optional<size_t> word_off{code_word_index(s.debug.trace_code_begin, s.debug.trace_ops.size(), inst)};
	uint8_t op{word_off ? s.debug.trace_ops[*word_off] : vm_trampoline_opcode(&s, inst)};
	print(stderr, "[d={} sp={}] {}", s.frames.size(), stack_top - s.stack_base, opcode_name(op));
	disasm_args(stderr, op, pc);

	print(stderr, "  | top:");
	long depth = stack_top - s.stack_base;
	long show = depth < 6 ? depth : 6;
	for (long i = show; i > 0; --i)
	{
		print(stderr, " {}", brief(stack_top[-i]));
	}
	std::fputc('\n', stderr);
}

#endif

namespace
{

	struct LambdaBlock
	{
		uint32_t pool_idx;
		uint64_t code_word_off;
		uint64_t code_words;
		size_t arity;
		bool is_n_ary;
		uint16_t n_locals;
		const char* name;
	};

	void print_source_loc(FILE* out, const LambdaDebug& dbg,
	                      const std::vector<std::string>& files, size_t off, size_t code_size)
	{
		const LambdaDebug::Line* line = dbg.find_line(off, code_size);
		if (line == nullptr || line->line == 0)
		{
			return;
		}
		std::string_view file = "?";
		if (line->file < files.size())
		{
			file = files[line->file];
		}
		print(out, "  ; {}:{}", file, line->line);
	}

	void disasm_code_block(FILE* out, Code* start, size_t n_words,
	                       const LambdaDebug& dbg,
	                       const std::vector<std::string>& files)
	{
		Code* p = start;
		Code* end = start + n_words;
		while (p < end)
		{
			size_t off = static_cast<size_t>(p - start);
			uint8_t tag = static_cast<uint8_t>(*p);
			Code* operand = p + OPCODE_WORDS;
			print(out, "  {:04}  {}", off, opcode_name(tag));
			disasm_args(out, tag, operand);
			print_source_loc(out, dbg, files, off, n_words);
			std::fputc('\n', out);
			p += opcode_step(tag, operand);
		}
	}

	const char* const_tag_name(ConstTag t)
	{
		switch (t)
		{
			case ConstTag::Number:     return "Number";
			case ConstTag::Boolean:    return "Boolean";
			case ConstTag::Character:  return "Character";
			case ConstTag::String:     return "String";
			case ConstTag::Symbol:     return "Symbol";
			case ConstTag::EmptyList:  return "EmptyList";
			case ConstTag::Unknown:    return "Unknown";
			case ConstTag::GlobalName: return "GlobalName";
			case ConstTag::Lambda:     return "Lambda";
		}
		return "?";
	}

	const uint8_t* disasm_pool_entry(FILE* out, const uint8_t* p, uint32_t idx, std::vector<LambdaBlock>& lambdas)
	{
		ConstTag tag = static_cast<ConstTag>(*p++);
		print(out, "  [{:4}] {:<10} ", idx, const_tag_name(tag));
		switch (tag)
		{
			case ConstTag::Number:
			{
				PoolNumber entry;
				std::memcpy(&entry, p, sizeof(entry));
				print(out, "{}\n", entry.value);
				return p + sizeof(entry);
			}
			case ConstTag::Boolean:
			{
				PoolBoolean entry;
				std::memcpy(&entry, p, sizeof(entry));
				print(out, "{}\n", entry.value ? "#t" : "#f");
				return p + sizeof(entry);
			}
			case ConstTag::Character:
			{
				PoolCharacter entry;
				std::memcpy(&entry, p, sizeof(entry));
				print(out, "U+{:04x}\n", entry.value);
				return p + sizeof(entry);
			}
			case ConstTag::String:
			{
				PoolString entry;
				std::memcpy(&entry, p, sizeof(entry));
				p += sizeof(entry);
				std::string_view text{reinterpret_cast<const char*>(p), entry.n_bytes};
				print(out, "\"{}\"\n", text);
				return p + entry.n_bytes;
			}
			case ConstTag::Symbol:
			case ConstTag::GlobalName:
			{
				const char* s = reinterpret_cast<const char*>(p);
				print(out, "\"{}\"\n", s);
				return p + std::strlen(s) + 1;
			}
			case ConstTag::EmptyList:
			case ConstTag::Unknown:
				std::fputc('\n', out);
				return p;
			case ConstTag::Lambda:
			{
				PoolLambda entry;
				std::memcpy(&entry, p, sizeof(entry));
				p += sizeof(entry);
				const char* name = reinterpret_cast<const char*>(p);
				print(out, "arity={}{} n_locals={} code_words={}", entry.is_n_ary ? "n-ary≥" : "",
				      entry.arity, entry.n_locals, entry.code_words);
				if (*name)
				{
					print(out, " name=\"{}\"", name);
				}
				std::fputc('\n', out);
				lambdas.push_back(
					{idx, entry.code_word_off, entry.code_words, entry.arity, entry.is_n_ary != 0, entry.n_locals, name});
				return p + std::strlen(name) + 1;
			}
		}
		return p;
	}

}

void disassemble(FILE* out, const uint8_t* bc, size_t bc_size)
{
	BytecodeLayout layout{parse_bytecode_layout(nullptr, bc, bc_size)};
	const BytecodeHeader& header{layout.header};

	std::vector<std::string> files;
	std::vector<LambdaDebug> source_maps;
	parse_debug_section(nullptr, layout.debug_begin, layout.debug_end, files, source_maps);

	print(out, "=== header ===\n");
	print(out, "  n_toplevel_slots = {}\n", header.n_toplevel_slots);
	print(out, "  n_constants      = {}\n", header.n_constants);
	print(out, "  code_words       = {}\n\n", header.code_words);

	print(out, "=== pool ===\n");
	const uint8_t* p = layout.pool_begin;
	std::vector<LambdaBlock> lambdas;
	for (uint32_t i = 0; i < header.n_constants; ++i)
	{
		p = disasm_pool_entry(out, p, i, lambdas);
	}
	JET_DIE_UNLESS(nullptr, p == layout.pool_end, "invalid bytecode: constant pool size mismatch");
	std::fputc('\n', out);

	JET_DIE_WHEN(nullptr, source_maps.size() != lambdas.size() + 1,
	             "invalid debug section: table count {} does not match {} lambdas plus toplevel",
	             source_maps.size(), lambdas.size());

	CodeImage image{layout.code_begin, static_cast<size_t>(header.code_words)};
	print(out, "=== toplevel code ({} words) ===\n", header.toplevel_words);
	disasm_code_block(out, image.words + header.toplevel_word_off, static_cast<size_t>(header.toplevel_words),
	                  source_maps[lambdas.size()], files);

	for (size_t li = 0; li < lambdas.size(); ++li)
	{
		const LambdaBlock& lb = lambdas[li];
		JET_DIE_UNLESS(nullptr, code_range_valid(lb.code_word_off, lb.code_words, header.code_words),
		               "invalid bytecode: lambda code range out of bounds");
		std::fputc('\n', out);
		print(out, "=== lambda [{}]", lb.pool_idx);
		if (*lb.name)
		{
			print(out, " {}", lb.name);
		}
		print(out, " ({} words, arity={}{}, n_locals={}) ===\n", lb.code_words,
		      lb.is_n_ary ? "n-ary≥" : "", lb.arity, lb.n_locals);
		disasm_code_block(out, image.words + lb.code_word_off, static_cast<size_t>(lb.code_words),
		                  source_maps[li], files);
	}
}
