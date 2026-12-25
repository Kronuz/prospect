// A merge's positions (docs/mechanisms/merge-positions.md): one flat buffer per merge with
// (offset, count) per posting, positions_reader appending into it, one reader per input.
//   digest   the merge of two segments, deletes in one, is the same bytes it was before the
//            buffer: their FNV-1a digest past strata's 16-byte prefix (its format version),
//            taken at prospect:4e676ab with this file
//            (`digest FILE` also writes the bytes to FILE).
//   counted  merging the same documents with four times the postings allocates under one more
//            per 20 postings: none per posting (operator new counted on the merging thread).
//   reuse    the same digest check over terms of one full position block and one count block
//            each, in a row: where a reopened positions reader's decoded block and counts
//            would be stale, as they are not; its digest taken at prospect:0113374.
//   terms    merging rare terms (most in one document of an input), their positions allocate
//            under one per 64 of the inputs' terms over the same documents without positions:
//            none per term (each input's positions reader is reopened, not rebuilt).
#include "count_new.hh"
#include "prospect/merge.hh"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <string_view>
#include <vector>

static int failures = 0;
#define CHECK(cond) \
	do { \
		if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); ++failures; } \
	} while (0)

namespace {

// `docs` documents from docid `first`: one in `sparse` of a 60-word vocabulary's terms (all of
// them at 1) with 1 to 3 positions, some indexed without positions, every 50th document with
// terms of 300 positions (full position blocks), keys and stored records.
std::string segment_of(std::uint64_t first, std::size_t docs, std::uint64_t seed, unsigned sparse, std::uint64_t& postings) {
	std::mt19937_64 r(seed);
	prospect::segment_writer w;
	std::vector<std::string> terms;
	std::vector<std::vector<std::uint32_t>> positions;
	std::vector<prospect::posting_input> in;
	for (std::size_t d = 0; d < docs; ++d) {
		terms.clear(), positions.clear(), in.clear();
		std::uint32_t pos = 0, length = 0;
		for (int t = 0; t < 60; ++t) {
			if (r() % sparse) { continue; }
			terms.push_back("w" + std::to_string(t) + (t % 7 ? "" : std::string(24, 'x')));
			auto& p = positions.emplace_back();
			const std::uint32_t wdf = (d % 50 == 0 && t < 4) ? 300 : 1 + std::uint32_t(r() % 3);
			if (r() % 9) {
				for (std::uint32_t k = 0; k < wdf; ++k) { p.push_back(pos += 1 + std::uint32_t(r() % 3)); }
			}
			length += wdf;
		}
		for (std::size_t i = 0; i < terms.size(); ++i) { in.push_back({terms[i], std::uint32_t(positions[i].empty() ? 1 + r() % 2 : positions[i].size()), positions[i]}); }
		postings += in.size();
		const std::string key = "Q" + std::to_string(first + d);
		w.add(first + d, in, length, "s" + std::to_string(first + d), 1, key);
	}
	return w.flush({std::uint8_t(seed), 2, 3});
}

// `docs` documents from docid `first`: term b<k> (k < 12) in about two in three, so 128 to 255
// postings each (one count block and a tail), with 1 position, or none in one posting of 9 (counts
// differ from wdf); 128 to 255 positions (one full block and a tail); a rare term per document.
std::string block_segment(std::uint64_t first, std::size_t docs, std::uint64_t seed) {
	std::mt19937_64 r(seed);
	prospect::segment_writer w;
	std::vector<std::string> names;
	std::vector<std::vector<std::uint32_t>> positions;
	std::vector<prospect::posting_input> in;
	for (std::size_t d = 0; d < docs; ++d) {
		names.clear(), positions.clear(), in.clear();
		std::uint32_t pos = 0;
		for (int k = 0; k < 12; ++k) {
			if (r() % 3 == 0) { continue; }
			names.push_back("b" + std::to_string(k));
			auto& p = positions.emplace_back();
			if (r() % 9) { p.push_back(pos += 1 + std::uint32_t(r() % 3)); }
		}
		names.push_back("c" + std::to_string(first + d));
		positions.emplace_back(1, pos + 1);
		for (std::size_t i = 0; i < names.size(); ++i) { in.push_back({names[i], 1, positions[i]}); }
		w.add(first + d, in, std::uint32_t(names.size()), "s" + std::to_string(first + d), 1, "Q" + std::to_string(first + d));
	}
	return w.flush({std::uint8_t(seed), 2, 3});
}

// `docs` documents from docid `first`, each with 20 draws of a 200,000-word vocabulary (terms
// ending in a tail of 1 to 3 positions, every 9th posting without any), or no positions at all.
std::string rare_segment(std::uint64_t first, std::size_t docs, std::uint64_t seed, bool with_positions, std::uint64_t& terms, std::uint64_t& postings) {
	std::mt19937_64 r(seed);
	prospect::segment_writer w;
	std::vector<std::string> names;
	std::vector<std::uint32_t> ids, wdfs;
	std::vector<std::vector<std::uint32_t>> positions;
	std::vector<prospect::posting_input> in;
	std::vector<bool> seen(200000);
	for (std::size_t d = 0; d < docs; ++d) {
		names.clear(), ids.clear(), wdfs.clear(), positions.clear(), in.clear();
		for (int k = 0; k < 20; ++k) { ids.push_back(std::uint32_t(r() % seen.size())); }
		std::sort(ids.begin(), ids.end());
		ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
		std::uint32_t pos = 0, length = 0;
		for (const std::uint32_t t : ids) {
			terms += !seen[t];
			seen[t] = true;
			names.push_back("r" + std::to_string(t));
			const std::uint32_t wdf = wdfs.emplace_back(1 + std::uint32_t(r() % 3));
			auto& p = positions.emplace_back();
			if (r() % 9) {
				for (std::uint32_t k = 0; k < wdf; ++k) { p.push_back(pos += 1 + std::uint32_t(r() % 3)); }
			}
			if (!with_positions) { p.clear(); }
			length += wdf;
		}
		for (std::size_t i = 0; i < names.size(); ++i) { in.push_back({names[i], wdfs[i], positions[i]}); }
		postings += in.size();
		w.add(first + d, in, length, "s" + std::to_string(first + d), 1, "Q" + std::to_string(first + d));
	}
	return w.flush({std::uint8_t(seed), 2, 3});
}

struct merged {
	std::string bytes;
	std::uint64_t postings = 0, allocations = 0;
};

// Two segments of `docs` documents each, every 7th of the first deleted, merged.
merged merge_two(std::size_t docs, unsigned sparse) {
	merged m;
	std::uint64_t a_postings = 0, b_postings = 0;
	const std::string fa = segment_of(1, docs, 11, sparse, a_postings), fb = segment_of(1 + docs, docs, 12, sparse, b_postings);
	m.postings = a_postings + b_postings;
	const prospect::segment a(fa), b(fb);
	std::vector<std::uint64_t> deleted((docs + 63) / 64);
	for (std::size_t o = 0; o < docs; o += 7) { deleted[o / 64] |= std::uint64_t(1) << (o % 64); }
	const std::vector<prospect::merge_source> sources{{&a, &deleted}, {&b, nullptr}};
	m.bytes.reserve(fa.size() + fb.size());
	strata::string_output out(m.bytes);
	strata::string_spill spill;
	m.allocations = count_news([&] { (void)prospect::merge_segments(sources, {9}, out, spill, {}); });
	return m;
}

// Two block segments of 300 documents merged, every 7th of the first deleted.
std::string merge_blocks() {
	const std::string fa = block_segment(1, 300, 31), fb = block_segment(301, 300, 32);
	const prospect::segment a(fa), b(fb);
	std::vector<std::uint64_t> deleted((300 + 63) / 64);
	for (std::size_t o = 0; o < 300; o += 7) { deleted[o / 64] |= std::uint64_t(1) << (o % 64); }
	const std::vector<prospect::merge_source> sources{{&a, &deleted}, {&b, nullptr}};
	std::string bytes;
	strata::string_output out(bytes);
	strata::string_spill spill;
	(void)prospect::merge_segments(sources, {9}, out, spill, {});
	return bytes;
}

// Two rare segments merged: its allocations, the inputs' terms and postings.
std::uint64_t merge_rare(bool with_positions, std::uint64_t& terms, std::uint64_t& postings) {
	terms = postings = 0;
	const std::string fa = rare_segment(1, 1500, 21, with_positions, terms, postings), fb = rare_segment(1501, 1500, 22, with_positions, terms, postings);
	const prospect::segment a(fa), b(fb);
	std::string bytes;
	bytes.reserve(fa.size() + fb.size());
	strata::string_output out(bytes);
	strata::string_spill spill;
	const std::vector<prospect::merge_source> sources{{&a, nullptr}, {&b, nullptr}};
	return count_news([&] { (void)prospect::merge_segments(sources, {9}, out, spill, {}); });
}

std::uint64_t fnv1a(std::string_view s) {
	std::uint64_t h = 1469598103934665603ull;
	for (const unsigned char c : s) { h = (h ^ c) * 1099511628211ull; }
	return h;
}

}  // namespace

int main(int argc, char** argv) {
	const std::string_view mode = argc > 1 ? argv[1] : "all";
	CHECK(count_news_counts());  // the counter sees this build's allocations
	if (mode == "digest" || mode == "all") {
		const merged m = merge_two(1500, 4);
		if (argc > 2) {  // the merged bytes, to compare
			std::FILE* f = std::fopen(argv[2], "wb");
			CHECK(f && std::fwrite(m.bytes.data(), 1, m.bytes.size(), f) == m.bytes.size() && std::fclose(f) == 0);
		}
		// Past strata's prefix: its bytes 8 to 15 are strata's format version and their CRC.
		const std::uint64_t digest = fnv1a(std::string_view(m.bytes).substr(strata::format::prefix_size));
		std::printf("digest: %zu bytes, fnv1a %016llx past the prefix\n", m.bytes.size(), (unsigned long long)digest);
		CHECK(m.bytes.size() == 149644);
		CHECK(digest == 0xabf5d2d36808143cull);
	}
	if (mode == "counted" || mode == "all") {
		// The same documents with four times the postings: what a document costs (strata's keys) cancels.
		const merged one = merge_two(1500, 4), four = merge_two(1500, 1);
		const std::uint64_t postings = four.postings - one.postings, allocations = four.allocations > one.allocations ? four.allocations - one.allocations : 0;
		std::printf("counted: %llu postings, %llu allocations; every term in every document: +%llu postings, +%llu allocations\n",
			(unsigned long long)one.postings, (unsigned long long)one.allocations, (unsigned long long)postings, (unsigned long long)allocations);
		CHECK(allocations * 20 < postings);  // under one per 20 postings (blocks, buffers' growth): none per posting
	}
	if (mode == "reuse" || mode == "all") {
		const std::string bytes = merge_blocks();
		const std::uint64_t digest = fnv1a(std::string_view(bytes).substr(strata::format::prefix_size));
		std::printf("reuse: %zu bytes, fnv1a %016llx past the prefix\n", bytes.size(), (unsigned long long)digest);
		CHECK(bytes.size() == 20184);
		CHECK(digest == 0x6a7b33e3561fbcb5ull);
	}
	if (mode == "terms" || mode == "all") {
		std::uint64_t terms = 0, bare_terms = 0, postings = 0, bare_postings = 0;
		const std::uint64_t with = merge_rare(true, terms, postings), bare = merge_rare(false, bare_terms, bare_postings);
		const std::uint64_t extra = with > bare ? with - bare : 0;
		std::printf("terms: %llu inputs' terms, %llu postings; with positions %llu allocations, without %llu: +%llu\n", (unsigned long long)terms,
			(unsigned long long)postings, (unsigned long long)with, (unsigned long long)bare, (unsigned long long)extra);
		CHECK(terms == bare_terms && postings == bare_postings && terms > 50000);
		CHECK(extra * 64 < terms);  // under one per 64 terms (the buffers' growth): none per term
	}
	std::printf("%s\n", failures ? "merge_positions: FAILED" : "merge_positions: ok");
	return failures ? 1 : 0;
}
