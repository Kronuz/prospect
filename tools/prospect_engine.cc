// prospect as a search-benchmark-game engine.
//   prospect_engine index DIR < corpus.json   one segment from JSON lines ("text": whitespace tokens)
//   prospect_engine fields DIR FILE flat|fields [SHARD]
//                                            one segment from a terms dump (fields-and-keys T1): lines
//                                            "doc\twdf\thex"; flat puts every term in one field, fields splits
//                                            them as Xapiand's engine fields; SHARD keeps one shard's documents
//   prospect_engine serve DIR                  "COMMAND\tquery" lines -> one count per line
//   prospect_engine terms DIR                  every term and its document frequency
//   prospect_engine dictstats DIR              the term dictionary's bytes by part
//   prospect_engine sections DIR               each section's kind and length, then the file size
//   prospect_engine check DIR                  every byte verified and every structure decoded
//   prospect_engine verify DIR < queries.txt   pruned top-k equals an exhaustive scan, k = 10, 100, 1000,
//                                            ordinals and scores, Lucene and Xapian BM25
//   prospect_engine bench DIR COMMAND RUNS [bm25_xapian] < queries.txt
//                                            per query: fastest of RUNS in-process runs, in µs,
//                                            on a segment file or an index's segments
//   prospect_engine churn DIR < ops            the soak's op stream through prospect::index (bench/soak):
//                                            "P\tid\ttext" upserts, "D\tid" deletes, "C" commits and
//                                            prints "C\tµs\tsegments", "Q\tCOMMAND\tquery" prints
//                                            "Q\tµs\tresult"
// Query syntax: words are optional, +word is required, -word is excluded, "a b" is a phrase.
#include "completion/posix.h"
#include "engine_query.hh"
#include "prospect/check.hh"
#include "prospect/index.hh"
#include "prospect/search.hh"
#include "prospect/searcher.hh"
#include "prospect/writer.hh"
#include "residency.hh"
#include "strata/core/budget.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <charconv>
#include <cmath>
#include <chrono>
#include <iomanip>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <map>
#include <unordered_map>
#include <iostream>
#include <string>

using namespace engine;

namespace {

std::string_view text_field(std::string_view line) {
	auto at = line.find("\"text\": \"");
	if (at == std::string_view::npos) { return {}; }
	at += 9;
	return line.substr(at, line.find('"', at) - at);
}

// The "id" field, stored like the baseline engines' stored id.
std::string_view id_field(std::string_view line) {
	auto at = line.find("\"id\": \"");
	if (at == std::string_view::npos) { return {}; }
	at += 7;
	return line.substr(at, line.find('"', at) - at);
}

// Lines from stdin in reads of up to 1 MiB: macOS's libc++ reads std::cin a character at a
// time through getc, locking stdin for each, whatever sync_with_stdio says. read(2) returns
// what is there, so an interactive client gets its answer.
class LineReader {
public:
	bool next(std::string& line) {
		line.clear();
		for (;;) {
			if (at_ == end_) {
				ssize_t count;
				do { count = ::read(0, buffer_.data(), buffer_.size()); } while (count < 0 && errno == EINTR);
				end_ = count > 0 ? static_cast<std::size_t>(count) : 0; at_ = 0;
				if (!end_) { return !line.empty(); }
			}
			auto* start = buffer_.data() + at_;
			auto* newline = static_cast<char*>(std::memchr(start, '\n', end_ - at_));
			if (newline) { line.append(start, newline); at_ = static_cast<std::size_t>(newline - buffer_.data()) + 1; return true; }
			line.append(start, buffer_.data() + end_); at_ = end_;
		}
	}
private:
	std::array<char, 1 << 20> buffer_{}; std::size_t at_ = 0, end_ = 0;
};

// Fills d with views into `s`, which the batch's transaction owns: the key, the text, which
// the index splits into its words at positions 1, 2, ... (split_text), and the id as the
// stored record.
void fill_document(prospect::document& d, strata::view_storage& s, std::string_view key, std::string_view id, std::string_view text) {
	const auto part = s.take<prospect::inverted_plugin::field_part>(1);
	part[0].text = s.copy(text);
	part[0].split_text = true;
	d.fields = part;
	d.key = key;
	d.length.reset();  // the words' count
	d.stored = s.copy(id);
}
// The operation's key, "Q" + id, in `s`.
std::string_view key_of(strata::view_storage& s, std::string_view id) {
	char* at = static_cast<char*>(s.take(id.size() + 1));
	at[0] = 'Q';
	std::memcpy(at + 1, id.data(), id.size());
	return {at, id.size() + 1};
}

// The tools proceed through a symlinked root and onto a shared directory, as a host that warns
// rather than refuses would, and say so on stderr.
static constexpr kronuz::journal::PosixIOOptions host_io{kronuz::journal::FlushMode::full, true, true};
template <class Index> static void warn_trust(const Index& ix) {
	if (const auto& w = ix.directory_trust_warning()) {
		std::cerr << "warning: the directory is " << (w->foreign_owner ? "owned by another user" : "writable by group or others") << '\n';
	}
}

// Phase 3's index: each document upserted by its key ("Q" + id, Xapiand's key bytes),
// the buffer flushing past PROSPECT_BUFFER_MB (default 256) on PROSPECT_THREADS inversion
// threads (default 1, D18) and merging by the tiered policy (PROSPECT_AUTO_MERGE=0 turns
// merges off), committed once at the end. Segments, versions,
// keys, and merges cost what Phase 3's gate measures (T4).
int index(const std::string& dir) {
	std::ios::sync_with_stdio(false);
	std::filesystem::create_directories(dir);
	std::filesystem::permissions(dir, std::filesystem::perms::group_write | std::filesystem::perms::others_write, std::filesystem::perm_options::remove);
	kronuz::journal::PosixIO io(dir, host_io);
	prospect::index::options o;
	o.keyed = true;
	const char* mb = std::getenv("PROSPECT_BUFFER_MB");
	o.buffer_share = (mb ? std::strtoull(mb, nullptr, 10) : 256) << 20;
	// PROSPECT_BUDGET_MB: the node's indexing budget (D17), this index's whole share of it,
	// which the gate calibrates to the reference engine's peak RSS (BENCHMARKS.md).
	std::unique_ptr<strata::byte_budget> budget;
	if (const char* node = std::getenv("PROSPECT_BUDGET_MB")) {
		budget = std::make_unique<strata::byte_budget>(std::strtoull(node, nullptr, 10) << 20);
		o.budget = budget.get();
		o.buffer_share = budget->capacity();
	}
	const char* merge = std::getenv("PROSPECT_AUTO_MERGE");
	o.auto_merge = !merge || std::string_view(merge) != "0";
	if (const char* threads = std::getenv("PROSPECT_THREADS")) { o.flush_threads = std::max<std::size_t>(1, std::strtoull(threads, nullptr, 10)); }
	// PROSPECT_IDENTITY_SEED: segment ids from a fixed base, so runs compare byte for byte.
	if (const char* seed = std::getenv("PROSPECT_IDENTITY_SEED")) { o.identity_seed = std::strtoull(seed, nullptr, 10); }
	const std::array<char, 16> uuid{'s', 't', 'r', 'a', 't', 'a', '-', 'b', 'e', 'n', 'c', 'h'};
	auto ix = prospect::index::create(io, o, uuid);
	warn_trust(ix);
	// The batch's operations and their bytes in the transaction's storage are reused, so both
	// keep their capacity.
	prospect::transaction t;
	t.fields = engine::declarations();
	std::size_t batched = 0;
	auto apply = [&] {
		if (!batched) { return; }
		t.ops.resize(batched);
		if (const auto v = ix.apply(t, {}); v.result != strata::verdict::accepted) {
			std::cerr << "rejected: verdict " << int(v.result) << " at operation " << v.op << " (key " << t.ops[v.op].key << ")\n";
			std::exit(1);
		}
		batched = 0;
		t.storage.clear();
	};
	std::string line;
	std::uint64_t n = 0;
	std::vector<std::string> keys;
	const bool keep_keys = std::getenv("PROSPECT_DELETE_EVERY") != nullptr;
	for (LineReader in; in.next(line);) {
		if (line.empty()) { continue; }
		if (batched == t.ops.size()) { t.ops.emplace_back(); }
		prospect::operation& op = t.ops[batched++];
		op.type = prospect::operation::replace_key;
		const auto id = id_field(line);
		op.key = key_of(t.storage, id);
		if (keep_keys) { keys.emplace_back(op.key); }
		fill_document(op.doc, t.storage, op.key, id, text_field(line));
		if (batched == 1000) { apply(); }
		if (++n % 100000 == 0) { std::cerr << n << '\n'; }
	}
	apply();
	// PROSPECT_DELETE_EVERY=N deletes every Nth document by key: T8's index with deletes.
	std::uint64_t deleted = 0;
	if (const char* every = std::getenv("PROSPECT_DELETE_EVERY"); every && std::strtoull(every, nullptr, 10)) {
		const auto step = std::strtoull(every, nullptr, 10);
		for (std::uint64_t i = 0; i < keys.size(); i += step, ++deleted) {
			if (batched == t.ops.size()) { t.ops.emplace_back(); }
			prospect::operation& op = t.ops[batched++];
			op = prospect::operation{};
			op.type = prospect::operation::delete_key;
			op.key = keys[i];
			if (batched == 1000) { apply(); }
		}
		apply();
	}
	ix.commit();
	std::cerr << "index: " << n << " documents, " << deleted << " deleted, " << ix.segments().size() << " segments\n";
	return 0;
}

// Merges every segment into one and commits: the "after merging" index of T8. The merge
// reorders (the default); PROSPECT_REORDER=0 keeps docid order, and PROSPECT_REORDER_THREADS
// bisects on that many threads.
int merge(const std::string& dir) {
	kronuz::journal::PosixIO io(dir, host_io);
	prospect::index::options o;
	o.keyed = true;
	if (const char* r = std::getenv("PROSPECT_REORDER"); r && std::string_view(r) == "0") { o.reordering = prospect::index::options::reorder_mode::off; }
	if (const char* t = std::getenv("PROSPECT_REORDER_THREADS")) { o.reorder_settings.bisection.threads = std::uint32_t(std::max(1L, std::strtol(t, nullptr, 10))); }
	if (const char* seed = std::getenv("PROSPECT_IDENTITY_SEED")) { o.identity_seed = std::strtoull(seed, nullptr, 10); }
	auto ix = prospect::index::open(io, o);
	warn_trust(ix);
	const auto start = std::chrono::steady_clock::now();
	ix.force_merge(1);
	ix.commit();
	const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	const bool ordered = ix.segments().size() != 1 || ix.segments()[0].seg()->core().docid_ordered();
	std::cerr << "merged: " << ix.segments().size() << " segments, " << (ordered ? "docid order" : "reordered") << ", " << secs << " s\n";
	return 0;
}

prospect::segment open(const std::string& dir, residency::file& file) {
	file = residency::file::open(dir + "/segment.sx");
	auto bytes = file.view({0, file.size()});
	return prospect::segment(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

int serve(const std::string& dir) {
	std::string line;
	std::cout.setf(std::ios::unitbuf);
	if (!std::filesystem::exists(dir + "/segment.sx")) {  // an index of segments (Phase 3)
		kronuz::journal::PosixIO io(dir, host_io);
		prospect::index::options o;
		o.keyed = true;
		auto ix = prospect::index::open(io, o);
		warn_trust(ix);
		std::vector<prospect::segment_snapshot> segs;
		for (const auto& v : ix.segments()) { segs.push_back({v.seg(), v.deleted, v.dead, &ix.fields()}); }
		for (LineReader in; in.next(line);) {
			const std::size_t tab = line.find('\t');
			std::cout << run(std::span<const prospect::segment_snapshot>(segs), std::string_view(line.data(), tab), std::string_view(line).substr(tab + 1)) << '\n';
		}
		return 0;
	}
	residency::file file;
	prospect::segment seg = open(dir, file);
	for (LineReader in; in.next(line);) {
		const std::size_t tab = line.find('\t');
		std::cout << run(seg, std::string_view(line.data(), tab), std::string_view(line).substr(tab + 1)) << '\n';
	}
	return 0;
}

int terms(const std::string& dir) {
	residency::file file;
	prospect::segment seg = open(dir, file);
	std::ios::sync_with_stdio(false);
	seg.get<prospect::inverted_plugin>().scan_terms([](std::uint32_t, std::string_view key, const prospect::format::term_info& info) {
		std::cout << key << '\t' << info.df << '\n';
		return true;
	});
	return 0;
}

// Every section's kind and length in bytes, in file order, then the file's size.
int sections(const std::string& dir) {
	residency::file file;
	prospect::segment seg = open(dir, file);
	for (const auto& e : seg.core().sections()) { std::cout << strata::format::name_of(e.kind) << '\t' << e.length << '\n'; }
	std::cout << "file\t" << file.size() << '\n';
	return 0;
}

// The term dictionary's bytes by part: raw keys and each encoded term-info field, against
// the terms and term_index sections; the difference is the dictionary's own structure
// (negative when prefix sharing saves more than its block headers cost).
int dictstats(const std::string& dir) {
	residency::file file;
	prospect::segment seg = open(dir, file);
	auto leb = [](std::uint64_t v) { std::uint64_t n = 1; while (v >= 128) { v >>= 7; ++n; } return n; };
	std::uint64_t terms = 0, single = 0, absolute = 0, keys = 0, values = 0, flags = 0, df = 0, cf = 0, ordinal = 0, impacts = 0;
	std::uint64_t postings_length = 0, postings_offset = 0, positions_length = 0, positions_offset = 0;
	prospect::format::term_run run;
	prospect::inverted_plugin::reader::term_cursor cursor(seg.get<prospect::inverted_plugin>());
	while (cursor.next()) {
		const std::string_view key = cursor.term(), value = cursor.value();
		const auto t = prospect::format::decode_term_info(value, run);
		const bool abs = t.flags & prospect::format::absolute;
		// The cursors an absolute entry stored: where its own bytes start.
		prospect::format::term_run run_before;
		run_before.postings = (t.flags & prospect::format::single_posting) ? run.postings : t.postings;
		run_before.positions = (t.flags & prospect::format::no_positions) ? run.positions : t.positions;
		++terms;
		absolute += abs;
		keys += key.size();
		values += value.size();
		df += leb(std::uint64_t(t.df) << 5);
		if (!(t.flags & prospect::format::cf_is_df)) { cf += leb(t.flags & prospect::format::single_posting ? t.single_wdf : t.cf); }
		if (abs) {
			postings_offset += leb(run_before.postings);
			positions_offset += leb(run_before.positions);
		}
		if (t.flags & prospect::format::single_posting) {
			++single;
			ordinal += leb(t.postings);
		} else {
			postings_length += leb(t.postings_length);
		}
		if (!(t.flags & prospect::format::no_positions)) { positions_length += leb(t.positions_length); }
		if (t.df >= strata::format::block) {
			std::string imp;
			prospect::format::encode_impacts(imp, t.impacts);
			impacts += imp.size();
		}
	}
	std::uint64_t section_terms = 0, section_index = 0;
	for (const auto& e : seg.core().sections()) {
		if (e.kind == strata::format::section::terms) { section_terms = e.length; }
		if (e.kind == strata::format::section::term_index) { section_index = e.length; }
	}
	auto row = [&](const char* name, std::uint64_t bytes) { std::printf("%-36s %14llu %8.2f B/term\n", name, (unsigned long long)bytes, double(bytes) / double(terms)); };
	std::printf("terms %llu, single-posting %llu, absolute offsets %llu\n", (unsigned long long)terms, (unsigned long long)single, (unsigned long long)absolute);
	row("keys (raw)", keys);
	row("value: df and flags", df);
	row("value: cf, or a single's wdf, unless 1", cf);
	row("value: single ordinal", ordinal);
	row("value: postings length", postings_length);
	row("value: postings cursor (absolute)", postings_offset);
	row("value: positions length", positions_length);
	row("value: positions cursor (absolute)", positions_offset);
	row("value: competitive pairs (df >= 128)", impacts);
	row("values total", values);
	row("terms section", section_terms);
	row("term_index section", section_index);
	std::printf("%-36s %14lld %8.2f B/term\n", "structure (terms - keys - values)", (long long)section_terms - (long long)(keys + values), (double(section_terms) - double(keys + values)) / double(terms));
	return values == flags + df + cf + ordinal + postings_length + postings_offset + positions_length + positions_offset + impacts ? 0 : 1;
}

// Dictionary experiments without reindexing: dictdump writes a segment's terms and
// infos to a file with this binary's reader; dictsim rebuilds the dictionary from that
// file with the termdict and term-info encoding the (possibly different) binary was built
// with, and prints its size.
int dictdump(const std::string& dir, const std::string& path) {
	residency::file file;
	prospect::segment seg = open(dir, file);
	std::FILE* out = std::fopen(path.c_str(), "wb");
	if (!out) { return 1; }
	auto u64 = [&](std::uint64_t v) { std::fwrite(&v, 8, 1, out); };
	seg.get<prospect::inverted_plugin>().scan_terms([&](std::uint32_t, std::string_view key, const prospect::format::term_info& t) {
		u64(key.size());
		std::fwrite(key.data(), 1, key.size(), out);
		for (std::uint64_t v : {std::uint64_t(t.flags), std::uint64_t(t.df), t.cf, t.postings, t.positions, std::uint64_t(t.single_wdf), t.postings_length, t.positions_length,
				 std::uint64_t(t.impacts.size())}) {
			u64(v);
		}
		for (const auto& i : t.impacts) { u64(std::uint64_t(i.wdf) << 8 | i.length); }
		return true;
	});
	std::fclose(out);
	return 0;
}

int dictsim(const std::string& path) {
	std::FILE* in = std::fopen(path.c_str(), "rb");
	if (!in) { return 1; }
	auto u64 = [&] {
		std::uint64_t v = 0;
		return std::fread(&v, 8, 1, in) == 1 ? std::optional<std::uint64_t>(v) : std::nullopt;
	};
	// A first pass over the keys for the dictionary's alphabet.
	std::array<bool, 256> used{};
	std::string key;
	while (auto n = u64()) {
		key.resize(*n);
		if (std::fread(key.data(), 1, *n, in) != *n) { break; }
		for (char c : key) { used[std::uint8_t(c)] = true; }
		std::uint64_t skip[9];
		if (std::fread(skip, 8, 9, in) != 9) { break; }
		std::fseek(in, long(8 * skip[8]), SEEK_CUR);
	}
	std::rewind(in);
	std::string alphabet;
	for (unsigned c = 0; c < 256; ++c) {
		if (used[c]) { alphabet.push_back(char(c)); }
	}
	termdict::builder b(alphabet);
	prospect::format::term_run run;
	std::uint64_t terms = 0;
	while (auto n = u64()) {
		key.resize(*n);
		if (std::fread(key.data(), 1, *n, in) != *n) { break; }
		prospect::format::term_info t;
		t.flags = std::uint8_t(*u64());
		t.df = std::uint32_t(*u64());
		t.cf = *u64();
		t.postings = *u64();
		t.positions = *u64();
		t.single_wdf = std::uint32_t(*u64());
		t.postings_length = *u64();
		t.positions_length = *u64();
		for (std::uint64_t k = *u64(); k; --k) {
			const std::uint64_t v = *u64();
			t.impacts.push_back({std::uint32_t(v >> 8), std::uint8_t(v)});
		}
		b.add(key, prospect::format::encode_term_info(t, run, b.next_is_restart()));
		++terms;
	}
	std::fclose(in);
	const auto tb = b.finish();
	std::printf("terms %llu: blocks %zu + index %zu = %zu bytes, %.2f B/term (restart interval %zu, blocks of %zu-%zu)\n", (unsigned long long)terms, tb.blocks.size(), tb.index.size(),
		tb.blocks.size() + tb.index.size(), double(tb.blocks.size() + tb.index.size()) / double(terms), termdict::restart_interval, termdict::min_block_entries, termdict::max_block_entries);
	return 0;
}

std::string query_of(const std::string& line) {
	auto at = line.find("\"query\": \"");
	if (at == std::string::npos) { return {}; }
	std::string q;
	for (std::size_t i = at + 10; i < line.size() && line[i] != '"'; ++i) { q.push_back(line[i] == '\\' ? line[++i] : line[i]); }
	return q;
}

// For every query, under both scoring schemes: the pruned top-k against a scan that
// scores every match, and the counts. Scores agree within 1e-9 relative, rank by rank;
// ordinals agree exactly, except that each run of hits whose scores agree within 1e-9
// must be drawn from the scan's documents with that score (ties compare as sets, since
// summation order can perturb near-equal scores).
// verify over an index's segments (T8, C14's form): for each query and both scoring
// schemes, an exhaustive scan of every live document with the snapshot's statistics,
// against the pruned multi-segment search at k = 10, 100, and 1000, counted and not. Ties
// at a score may resolve to any of the tied documents.
int verify_index(const std::string& dir) {
	kronuz::journal::PosixIO io(dir, host_io);
	prospect::index::options o;
	o.keyed = true;
	auto ix = prospect::index::open(io, o);
	warn_trust(ix);
	std::vector<prospect::segment_snapshot> segs;
	for (const auto& v : ix.segments()) { segs.push_back({v.seg(), v.deleted, v.dead, &ix.fields()}); }
	std::span<const prospect::segment_snapshot> view(segs);
	std::size_t queries = 0, mismatches = 0;
	auto close = [](double a, double b) { return std::abs(a - b) <= 1e-9 * std::max(1.0, std::max(a, b)); };
	LineReader in; for (std::string line; in.next(line);) {
		const std::string q = query_of(line);
		if (q.empty()) { continue; }
		++queries;
		const parsed p = parse(q);
		for (const auto scheme : {prospect::scheme::bm25, prospect::scheme::bm25_xapian}) {
			prospect::term_table table(view);
			auto builder = [&](const prospect::segment& seg) { return build(seg, p, scheme, &table); };
			std::vector<prospect::doc_hit> scan;
			for (const auto& sv : segs) {
				auto all = builder(*sv.seg);
				if (!all) { continue; }
				for (auto d = all->next(); d != strata::no_more_docs; d = all->next()) {
					if (sv.deleted && ((*sv.deleted)[d >> 6] >> (d & 63)) & 1) { continue; }
					scan.push_back({sv.seg->core().docid(d), all->score()});
				}
			}
			std::sort(scan.begin(), scan.end(), [](const auto& a, const auto& b) { return a.score != b.score ? a.score > b.score : a.docid < b.docid; });
			bool ok = prospect::search_count(view, builder) == scan.size();
			for (const std::size_t k : {10u, 100u, 1000u}) {
				for (const bool with_count : {true, false}) {
					std::uint64_t counted = 0;
					const auto hits = prospect::search(view, builder, k, with_count ? &counted : nullptr);
					const std::size_t n = std::min<std::size_t>(k, scan.size());
					ok = ok && (!with_count || counted == scan.size()) && hits.size() == n;
					for (std::size_t a = 0; ok && a < n;) {
						std::size_t b = a + 1;
						while (b < n && close(scan[b].score, scan[a].score)) { ++b; }
						std::vector<std::uint64_t> tied, got;
						for (std::size_t i = a; i < scan.size() && close(scan[i].score, scan[a].score); ++i) { tied.push_back(scan[i].docid); }
						for (std::size_t i = a; i > 0 && close(scan[i - 1].score, scan[a].score); --i) { tied.push_back(scan[i - 1].docid); }
						for (std::size_t i = a; i < b; ++i) { ok = ok && close(hits[i].score, scan[i].score); got.push_back(hits[i].docid); }
						std::sort(tied.begin(), tied.end()); std::sort(got.begin(), got.end());
						ok = ok && std::adjacent_find(got.begin(), got.end()) == got.end() && std::includes(tied.begin(), tied.end(), got.begin(), got.end());
						a = b;
					}
					if (!ok) { break; }
				}
				if (!ok) {
					++mismatches;
					std::cout << "MISMATCH " << (scheme == prospect::scheme::bm25 ? "bm25" : "bm25_xapian") << " k=" << k << '\t' << q << '\n';
					break;
				}
			}
		}
	}
	std::cout << queries << " queries, " << mismatches << " mismatches over " << segs.size() << " segments\n";
	return mismatches ? 1 : 0;
}

// Every query's top k at k = 10, 100, and 1,000 under both schemes, as docids and exact
// scores (%a), with the live count: two indexes of the same documents print the same lines
// whatever their segments' order (reordering.md D5, the scale check).
// With PROSPECT_DUMP_COUNT=0, without the count (the uncounted, pruned path).
int dump(const std::string& dir) {
	kronuz::journal::PosixIO io(dir, host_io);
	prospect::index::options o;
	o.keyed = true;
	auto ix = prospect::index::open(io, o);
	warn_trust(ix);
	std::vector<prospect::segment_snapshot> segs;
	for (const auto& v : ix.segments()) { segs.push_back({v.seg(), v.deleted, v.dead, &ix.fields()}); }
	const char* count_env = std::getenv("PROSPECT_DUMP_COUNT");
	const bool with_count = !count_env || std::string_view(count_env) != "0";
	LineReader in;
	for (std::string line; in.next(line);) {
		const std::string q = query_of(line);
		if (q.empty()) { continue; }
		const parsed p = parse(q);
		for (const auto scheme : {prospect::scheme::bm25, prospect::scheme::bm25_xapian}) {
			for (std::size_t k : {10u, 100u, 1000u}) {
				std::uint64_t n = 0;
				const auto hits = search_snapshot(segs, p, k, scheme, with_count ? &n : nullptr);
				std::printf("%s\t%d\t%zu\t%llu", q.c_str(), int(scheme), k, (unsigned long long)n);
				for (const auto& h : hits) { std::printf(" %llu:%a", (unsigned long long)h.docid, h.score); }
				std::printf("\n");
			}
		}
	}
	return 0;
}

int verify(const std::string& dir) {
	if (!std::filesystem::exists(dir + "/segment.sx")) { return verify_index(dir); }
	residency::file file;
	prospect::segment seg = open(dir, file);
	std::size_t queries = 0, mismatches = 0;
	auto close = [](double a, double b) { return std::abs(a - b) <= 1e-9 * std::max(1.0, std::max(a, b)); };
	LineReader in; for (std::string line; in.next(line);) {
		const std::string q = query_of(line);
		if (q.empty()) { continue; }
		++queries;
		const parsed p = parse(q);
		for (const auto scheme : {prospect::scheme::bm25, prospect::scheme::bm25_xapian}) {
			auto all = build(seg, p, scheme);
			if (!all) { break; }
			std::vector<prospect::hit> scan;
			for (auto d = all->next(); d != strata::no_more_docs; d = all->next()) { scan.push_back({d, all->score()}); }
			std::sort(scan.begin(), scan.end(), [](const auto& a, const auto& b) { return a.score != b.score ? a.score > b.score : a.ord < b.ord; });
			auto counted = build(seg, p, scheme);
			bool ok = prospect::count(*counted) == scan.size();
			for (std::size_t k : {10u, 100u, 1000u}) {
				auto pruned = build(seg, p, scheme);
				const auto hits = prospect::top_k(seg, *pruned, k);
				const std::size_t n = std::min<std::size_t>(k, scan.size());
				ok = ok && hits.size() == n;
				for (std::size_t a = 0; ok && a < n;) {
					std::size_t b = a + 1;
					while (b < n && close(scan[b].score, scan[a].score)) { ++b; }
					// Every scan document with this score, beyond the cut at k too.
					std::vector<strata::ordinal_t> tied;
					for (std::size_t i = a; i < scan.size() && close(scan[i].score, scan[a].score); ++i) { tied.push_back(scan[i].ord); }
					for (std::size_t i = a; i > 0 && close(scan[i - 1].score, scan[a].score); --i) { tied.push_back(scan[i - 1].ord); }
					std::sort(tied.begin(), tied.end());
					std::vector<strata::ordinal_t> got;
					for (std::size_t i = a; i < b; ++i) {
						ok = ok && close(hits[i].score, scan[i].score);
						got.push_back(hits[i].ord);
					}
					std::sort(got.begin(), got.end());
					ok = ok && std::adjacent_find(got.begin(), got.end()) == got.end() && std::includes(tied.begin(), tied.end(), got.begin(), got.end());
					a = b;
				}
				if (!ok) {
					++mismatches;
					std::cout << "MISMATCH " << (scheme == prospect::scheme::bm25 ? "bm25" : "bm25_xapian") << " k=" << k << '\t' << q << '\n';
					break;
				}
			}
		}
	}
	std::cout << queries << " queries, " << mismatches << " mismatches\n";
	return mismatches ? 1 : 0;
}

// Times each query of queries.txt (the harness's JSON lines: {"query": "...", "tags": [...]})
// with answer(query): the fastest of runs, in µs.
template <class Answer>
int bench_queries(int runs, Answer&& answer) {
	LineReader in; for (std::string line; in.next(line);) {
		auto at = line.find("\"query\": \"");
		if (at == std::string::npos) { continue; }
		std::string unescaped;
		for (std::size_t i = at + 10; i < line.size() && line[i] != '"'; ++i) { unescaped.push_back(line[i] == '\\' ? line[++i] : line[i]); }
		double best = 1e300;
		std::uint64_t result = 0;
		for (int r = 0; r < runs; ++r) {
			auto t0 = std::chrono::steady_clock::now();
			result = answer(std::string_view(unescaped));
			best = std::min(best, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
		}
		std::cout << std::fixed << std::setprecision(1) << best << '\t' << result << '\t' << unescaped << '\n';
	}
	return 0;
}

// A segment file (segment.sx) is searched alone; an index directory through the
// snapshot of its segments, as serve answers, so a multi-segment index and its merged
// form time alike.
int bench(const std::string& dir, std::string_view command, int runs, prospect::scheme scheme) {
	if (!std::filesystem::exists(dir + "/segment.sx")) {
		kronuz::journal::PosixIO io(dir, host_io);
		prospect::index::options o;
		o.keyed = true;
		auto ix = prospect::index::open(io, o);
		warn_trust(ix);
		std::vector<prospect::segment_snapshot> segs;
		for (const auto& v : ix.segments()) { segs.push_back({v.seg(), v.deleted, v.dead, &ix.fields()}); }
		std::cerr << "bench: " << segs.size() << " segments\n";
		const std::span<const prospect::segment_snapshot> view(segs);
		return bench_queries(runs, [&](std::string_view query) { return run(view, command, query, scheme); });
	}
	residency::file file;
	prospect::segment seg = open(dir, file);
	return bench_queries(runs, [&](std::string_view query) { return run(seg, command, query, scheme); });
}

}  // namespace

// Bytes of each section in the page cache (mincore over a fresh mapping): run after
// serving, without dropping caches, to attribute serving memory by section.
int resident(const std::string& dir) {
	const std::string path = dir + "/segment.sx";
	const int fd = ::open(path.c_str(), O_RDONLY);
	if (fd < 0) { return 1; }
	struct stat st;
	::fstat(fd, &st);
	const std::size_t size = std::size_t(st.st_size), page = std::size_t(::sysconf(_SC_PAGESIZE));
	void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
	::close(fd);
	if (map == MAP_FAILED) { return 1; }
	std::vector<unsigned char> in((size + page - 1) / page);
	auto core = [&]<class A, class T>(int (*f)(A, std::size_t, T*)) { return f(map, size, reinterpret_cast<T*>(in.data())); };  // char* on macOS
	if (core(&::mincore) != 0) { return 1; }
	const std::string_view bytes(static_cast<const char*>(map), size);
	const auto toc = strata::format::decode_toc(bytes, strata::format::decode_footer(bytes));
	std::uint64_t total = 0;
	for (const auto& e : toc) {
		std::uint64_t held = 0;  // the section's bytes on resident pages
		for (std::uint64_t p = e.offset / page; p * page < e.offset + e.length; ++p) {
			if (in[p] & 1) { held += std::min<std::uint64_t>((p + 1) * page, e.offset + e.length) - std::max<std::uint64_t>(p * page, e.offset); }
		}
		total += held;
		std::printf("%-12s %12llu bytes %10.1f MB resident (%.1f%%)\n", strata::format::name_of(e.kind), (unsigned long long)e.length, double(held) / 1e6,
			e.length ? 100.0 * double(held) / double(e.length) : 0.0);
	}
	std::printf("total %.1f MB resident of %.1f MB\n", double(total) / 1e6, double(size) / 1e6);
	::munmap(map, size);
	return 0;
}

// A document of whitespace tokens: each distinct token with its wdf and positions, the
// key (F8), and the id stored.

int churn(const std::string& dir) {
	std::ios::sync_with_stdio(false);
	std::filesystem::create_directories(dir);
	// PosixIO refuses a directory others can write; a umask of 002 leaves group write on.
	std::filesystem::permissions(dir, std::filesystem::perms::group_write | std::filesystem::perms::others_write, std::filesystem::perm_options::remove);
	kronuz::journal::PosixIO io(dir, host_io);
	prospect::index::options o;
	o.keyed = true;
	o.auto_merge = true;
	const std::array<char, 16> uuid{'s', 't', 'r', 'a', 't', 'a', '-', 's', 'o', 'a', 'k'};
	auto ix = prospect::index::create(io, o, uuid);
	warn_trust(ix);
	using clock = std::chrono::steady_clock;
	auto us = [](clock::time_point t) { return std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t).count(); };
	prospect::transaction t;
	t.fields = engine::declarations();
	auto apply = [&] {
		if (t.ops.empty()) { return; }
		if (ix.apply(t, {}).result != strata::verdict::accepted) { std::cerr << "rejected\n"; std::exit(1); }
		t.ops.clear();
		t.storage.clear();
	};
	std::string line;
	for (LineReader in; in.next(line);) {
		const std::string_view l = line;
		if (l.empty()) { continue; }
		const std::size_t a = l.find('\t'), b = a == std::string_view::npos ? a : l.find('\t', a + 1);
		switch (l[0]) {
		case 'P': {
			prospect::operation op;
			op.type = prospect::operation::replace_key;
			op.key = key_of(t.storage, l.substr(a + 1, b - a - 1));
			fill_document(op.doc, t.storage, op.key, l.substr(a + 1, b - a - 1), l.substr(b + 1));
			t.ops.push_back(std::move(op));
			if (t.ops.size() == 1000) { apply(); }
			break;
		}
		case 'D': {
			prospect::operation op;
			op.type = prospect::operation::delete_key;
			op.key = key_of(t.storage, l.substr(a + 1));
			t.ops.push_back(std::move(op));
			if (t.ops.size() == 1000) { apply(); }
			break;
		}
		case 'C': {
			apply();
			const auto start = clock::now();
			ix.commit();
			std::cout << "C\t" << us(start) << '\t' << ix.segments().size() << std::endl;
			break;
		}
		case 'Q': {
			const std::string_view command = l.substr(a + 1, b - a - 1), query = l.substr(b + 1);
			const auto start = clock::now();
			std::vector<prospect::segment_snapshot> segs;
			for (const auto& v : ix.segments()) { segs.push_back({v.seg(), v.deleted, v.dead, &ix.fields()}); }
			// As serve answers it: weights from the snapshot's statistics, not each segment's.
			const std::uint64_t result = run(std::span<const prospect::segment_snapshot>(segs), command, query);
			std::cout << "Q\t" << us(start) << '\t' << result << std::endl;
			break;
		}
		}
	}
	apply();
	ix.commit();
	std::cout.flush();
	return 0;
}

// Xapiand's engine field of a term: its prefix up to and including the type character (the
// first capital letter of a dot-separated part; a leading Z keeps the stem field apart).
static bool engine_field(const std::string& t, std::size_t& prefix) {
	std::size_t i = !t.empty() && t[0] == 'Z' ? 1 : 0;
	while (i < t.size()) {
		if (t[i] >= 'A' && t[i] <= 'Z') { prefix = i + 1; return true; }
		const auto dot = t.find('.', i);
		if (dot == std::string::npos) { return false; }
		i = dot + 1;
	}
	return false;
}

static std::string unhex(std::string_view h) {
	std::string out;
	auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
	for (std::size_t i = 0; i + 1 < h.size(); i += 2) { out.push_back(char(nibble(h[i]) << 4 | nibble(h[i + 1]))); }
	return out;
}

// T1's index: a terms dump (xapiand_terms.py) as one segment. Q (the key) and V (the version) are
// left out as in the design's probe; field ids follow first use; a document's length is the sum
// of its wdf.
int fields_index(const std::string& dir, const std::string& file, std::string_view mode, const char* shard) {
	const bool split = mode == "fields";
	if (!split && mode != "flat") { return 2; }
	struct posting {
		std::uint32_t field;
		std::string term;
		std::uint32_t wdf;
	};
	std::vector<std::vector<posting>> docs;
	std::vector<std::string> names;
	std::map<std::string, std::uint32_t> ids;
	std::string current;
	std::ifstream in(file);
	std::string line;
	const std::string only = shard ? std::string(shard) + ":" : std::string();
	while (std::getline(in, line)) {
		const auto a = line.find('\t'), b = line.find('\t', a + 1);
		if (b == std::string::npos) { continue; }
		const std::string doc = line.substr(0, a);
		if (!only.empty() && !doc.starts_with(only)) { continue; }
		const std::string term = unhex(std::string_view(line).substr(b + 1));
		std::size_t prefix = 0;
		if (!engine_field(term, prefix)) { std::cerr << "no field in a term of " << doc << '\n'; return 1; }
		const std::string name = term.substr(0, prefix);
		if (name == "Q" || name == "V") { continue; }
		if (doc != current || docs.empty()) { docs.emplace_back(); current = doc; }
		const std::string field_name = split ? name : "t";
		const auto [it, fresh] = ids.emplace(field_name, std::uint32_t(names.size()));
		if (fresh) { names.push_back(field_name); }
		docs.back().push_back({it->second, split ? term.substr(prefix) : term, std::uint32_t(std::strtoul(line.c_str() + a + 1, nullptr, 10))});
	}
	std::filesystem::create_directories(dir);
	kronuz::journal::PosixIO io(dir, host_io);
	prospect::index::options o;
	o.buffer_share = std::uint64_t(8) << 30;
	o.auto_merge = false;
	const std::array<char, 16> uuid{'f', 'i', 'e', 'l', 'd', 's', '-', 't', '1'};
	auto ix = prospect::index::create(io, o, uuid);
	prospect::transaction t;
	for (const auto& n : names) { t.fields.push_back({n, strata::field_role::indexed, strata::field_postings::freqs, false}); }
	auto apply = [&] {
		if (t.ops.empty()) { return; }
		if (ix.apply(t, {}).result != strata::verdict::accepted) { std::cerr << "rejected\n"; std::exit(1); }
		t.ops.clear();
		t.storage.clear();
	};
	std::vector<std::uint32_t> fields;  // a document's fields in first use
	for (const auto& d : docs) {
		prospect::operation op;
		op.type = prospect::operation::add;
		fields.clear();
		for (const auto& p : d) {
			if (std::find(fields.begin(), fields.end(), p.field) == fields.end()) { fields.push_back(p.field); }
		}
		const auto parts = t.storage.take<prospect::inverted_plugin::field_part>(fields.size());
		for (std::size_t i = 0; i < fields.size(); ++i) {
			parts[i].field = strata::field_ref::declared(fields[i]);
			const auto terms = t.storage.take<prospect::term_entry>(std::size_t(std::count_if(d.begin(), d.end(), [&](const posting& p) { return p.field == fields[i]; })));
			std::size_t at = 0;
			for (const auto& p : d) {
				if (p.field != fields[i]) { continue; }
				terms[at++] = {p.term, p.wdf, {}};
				parts[i].length += p.wdf;
			}
			parts[i].terms = terms;
		}
		op.doc.fields = parts;
		t.ops.push_back(std::move(op));
		if (t.ops.size() == 1000) { apply(); }
	}
	apply();
	ix.commit();
	std::cerr << "fields: " << docs.size() << " documents, " << names.size() << " fields, " << ix.segments().size() << " segments\n";
	// Each section's kind and length, summed over the segments, as `sections` prints one segment's.
	std::map<std::string, std::uint64_t> sizes;
	for (const auto& v : ix.segments()) {
		for (const auto& e : v.seg()->core().sections()) { sizes[strata::format::name_of(e.kind)] += e.length; }
	}
	for (const auto& [name, length] : sizes) { std::cout << name << '\t' << length << '\n'; }
	return 0;
}

int main(int argc, char** argv) {
	const std::string mode = argc > 1 ? argv[1] : "";
	if (mode == "index" && argc == 3) { return index(argv[2]); }
	if (mode == "fields" && (argc == 5 || argc == 6)) { return fields_index(argv[2], argv[3], argv[4], argc == 6 ? argv[5] : nullptr); }
	if (mode == "merge" && argc == 3) { return merge(argv[2]); }
	if (mode == "serve" && argc == 3) { return serve(argv[2]); }
	if (mode == "terms" && argc == 3) { return terms(argv[2]); }
	if (mode == "sections" && argc == 3) { return sections(argv[2]); }
	if (mode == "dictstats" && argc == 3) { return dictstats(argv[2]); }
	if (mode == "dictdump" && argc == 4) { return dictdump(argv[2], argv[3]); }
	if (mode == "check" && argc == 3) {
		residency::file file;
		prospect::segment seg = open(argv[2], file);
		prospect::check_report r;
		strata::check_segment(seg, nullptr, r);
		std::printf("ok: %llu documents, %llu terms, %llu postings, %llu positions, %llu stored bytes\n", (unsigned long long)r.documents, (unsigned long long)r.terms,
			(unsigned long long)r.postings, (unsigned long long)r.positions, (unsigned long long)r.stored_bytes);
		return 0;
	}
	if (mode == "resident" && argc == 3) { return resident(argv[2]); }
	if (mode == "dictsim" && argc == 3) { return dictsim(argv[2]); }
	if (mode == "verify" && argc == 3) { return verify(argv[2]); }
	if (mode == "dump" && argc == 3) { return dump(argv[2]); }
	if (mode == "churn" && argc == 3) { return churn(argv[2]); }
	if (mode == "bench" && (argc == 5 || argc == 6)) {
		const bool xapian = argc == 6 && std::string_view(argv[5]) == "bm25_xapian";
		return bench(argv[2], argv[3], std::atoi(argv[4]), xapian ? prospect::scheme::bm25_xapian : prospect::scheme::bm25);
	}
	std::cerr << "usage: prospect_engine index|serve|terms|dictstats|verify|dump|check|resident|churn DIR | bench DIR COMMAND RUNS < queries\n";
	return 2;
}
