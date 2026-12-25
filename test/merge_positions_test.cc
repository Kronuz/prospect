// A merge's positions (docs/mechanisms/document-views.md): one flat buffer per merge with
// (offset, count) per posting, and positions_reader appending into it.
//   digest   the merge of two segments, deletes in one, is the same bytes it was before the
//            buffer: their FNV-1a digest past strata's 16-byte prefix (its format version),
//            taken at prospect:4e676ab with this file
//            (`digest FILE` also writes the bytes to FILE).
//   counted  merging the same documents with four times the postings allocates under one more
//            per 20 postings: none per posting (operator new counted on the merging thread).
#include "count_new.hh"
#include "prospect/merge.hh"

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
	std::printf("%s\n", failures ? "merge_positions: FAILED" : "merge_positions: ok");
	return failures ? 1 : 0;
}
