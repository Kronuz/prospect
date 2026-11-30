// The minimum-match disjunction on the quick bench corpus (bench/quick/synth_corpus.py): for
// queries of n mid-frequency terms (more-like-this's shape) and m from 1 (the OR) to n, top 10
// and top 1000 checked against the exhaustive result (every match scored, sorted), the postings
// read against the OR's, and the time, best of RUNS per query with the arms interleaved.
//
//   min_should_match_bench CORPUS.json [DOCS] [QUERIES] [RUNS]
//
// Prints a row per (n, m, k): queries, mismatches against the exhaustive top k, postings read
// over the OR's (summed), and the geometric mean over queries of the time over the OR's.
#include "prospect/operators.hh"
#include "prospect/search.hh"
#include "prospect/writer.hh"

#include "min_should_match_reads.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace p = prospect;
using strata::no_more_docs;
using strata::ordinal_t;

namespace {

struct corpus {
	std::unique_ptr<p::segment> seg;
	std::string file;
	std::vector<std::pair<std::string, std::uint64_t>> terms;  // term, df
	std::size_t docs = 0;

	corpus(const char* path, std::size_t limit) {
		std::ifstream in(path);
		p::segment_writer w;
		std::unordered_map<std::string, std::uint64_t> df;
		for (std::string line; docs < limit && std::getline(in, line);) {
			const std::size_t at = line.find("\"text\": \"");
			if (at == std::string::npos) { continue; }
			const std::size_t from = at + 9, to = line.find('"', from);
			std::map<std::string, std::vector<std::uint32_t>> positions;
			std::uint32_t pos = 0;
			for (std::size_t i = from; i < to;) {
				std::size_t j = line.find(' ', i);
				if (j == std::string::npos || j > to) { j = to; }
				if (j > i) { positions[line.substr(i, j - i)].push_back(++pos); }
				i = j + 1;
			}
			std::vector<p::posting_input> post;
			for (auto& [t, ps] : positions) {
				post.push_back({t, std::uint32_t(ps.size()), ps});
				++df[t];
			}
			w.add(++docs, post, pos);
		}
		file = w.flush({});
		seg = std::make_unique<p::segment>(file);
		terms.assign(df.begin(), df.end());
		std::sort(terms.begin(), terms.end());
	}
	const p::inverted_plugin::reader& rd() const { return seg->get<p::inverted_plugin>(); }
	p::scorer_ptr term(const std::string& t) const {
		auto info = rd().term(0, t);
		return info ? std::make_unique<p::term_scorer>(rd(), *info) : nullptr;
	}
};

using clock_type = std::chrono::steady_clock;

}  // namespace

int main(int argc, char** argv) {
	if (argc < 2) {
		std::fprintf(stderr, "usage: min_should_match_bench CORPUS.json [DOCS] [QUERIES] [RUNS]\n");
		return 2;
	}
	const std::size_t limit = argc > 2 ? std::size_t(std::atoll(argv[2])) : 200000;
	const std::size_t per_n = argc > 3 ? std::size_t(std::atoll(argv[3])) : 20;
	const int runs = argc > 4 ? std::atoi(argv[4]) : 5;
	const auto t0 = clock_type::now();
	corpus c(argv[1], limit);
	const auto t1 = clock_type::now();
	std::printf("# corpus %zu documents, %zu terms, indexed in %.1f s\n", c.docs, c.terms.size(), std::chrono::duration<double>(t1 - t0).count());
	// Mid-frequency terms, as more-like-this picks them: df from 0.05% to 5% of the documents.
	std::vector<std::string> pool;
	for (const auto& [t, df] : c.terms) {
		if (df * 2000 >= c.docs && df * 20 <= c.docs) { pool.push_back(t); }
	}
	std::printf("# %zu terms in the pool\n", pool.size());
	std::mt19937_64 rng(20261130);
	int mismatches = 0;
	std::printf("n\tm\tk\tqueries\tmismatch\treads\treads_or\treads_ratio\ttime_ratio_gmean\tms_m\tms_or\n");
	for (std::size_t n : {4u, 8u, 16u, 32u}) {
		std::vector<std::vector<std::string>> queries(per_n);
		for (auto& q : queries) {
			std::sample(pool.begin(), pool.end(), std::back_inserter(q), n, rng);
			std::shuffle(q.begin(), q.end(), rng);
		}
		std::vector<std::size_t> ms = {1, 2, std::max<std::size_t>(1, n * 30 / 100), n / 2, n};
		std::sort(ms.begin(), ms.end());
		ms.erase(std::unique(ms.begin(), ms.end()), ms.end());
		auto make = [&](const std::vector<std::string>& q, std::size_t m, std::uint64_t* reads) -> p::scorer_ptr {
			std::vector<p::scorer_ptr> kids;
			for (const auto& t : q) {
				auto s = c.term(t);
				if (reads) { s = std::make_unique<p::testing::counting_reads>(std::move(s), *reads); }
				kids.push_back(std::move(s));
			}
			return std::make_unique<p::disjunction_scorer>(std::move(kids), m);
		};
		for (std::size_t k : {10u, 1000u}) {
			// best[q][mi]: the best time of query q at ms[mi], arms interleaved per run.
			std::vector<std::vector<double>> best(queries.size(), std::vector<double>(ms.size(), 1e300));
			for (int r = 0; r < runs; ++r) {
				for (std::size_t qi = 0; qi < queries.size(); ++qi) {
					for (std::size_t j = 0; j < ms.size(); ++j) {
						const std::size_t mi = (j + std::size_t(r)) % ms.size();
						const auto a = clock_type::now();
						auto s = make(queries[qi], ms[mi], nullptr);
						auto hits = p::top_k(*c.seg, *s, k);
						const double t = std::chrono::duration<double>(clock_type::now() - a).count();
						best[qi][mi] = std::min(best[qi][mi], t);
						if (hits.empty() && ms[mi] == 1) { std::fprintf(stderr, "empty OR\n"); }
					}
				}
			}
			std::uint64_t or_reads = 0;
			for (const auto& q : queries) {
				auto s = make(q, 1, &or_reads);
				p::top_k(*c.seg, *s, k);
			}
			for (std::size_t mi = 0; mi < ms.size(); ++mi) {
				const std::size_t m = ms[mi];
				int bad = 0;
				std::uint64_t reads = 0;
				double log_ratio = 0, sum_m = 0, sum_or = 0;
				for (std::size_t qi = 0; qi < queries.size(); ++qi) {
					// The exhaustive result: every match scored, best first, ties by ordinal.
					std::vector<p::hit> all;
					auto e = make(queries[qi], m, nullptr);
					for (ordinal_t d = e->next(); d != no_more_docs; d = e->next()) { all.push_back({d, e->score()}); }
					std::sort(all.begin(), all.end(), [](const p::hit& a, const p::hit& b) { return a.score != b.score ? a.score > b.score : a.ord < b.ord; });
					all.resize(std::min(all.size(), k));
					auto s = make(queries[qi], m, &reads);
					const auto hits = p::top_k(*c.seg, *s, k);
					bool same = hits.size() == all.size();
					for (std::size_t i = 0; same && i < hits.size(); ++i) { same = hits[i].ord == all[i].ord && hits[i].score == all[i].score; }
					bad += !same;
					log_ratio += std::log(best[qi][mi] / best[qi][0]);
					sum_m += best[qi][mi];
					sum_or += best[qi][0];
				}
				mismatches += bad;
				std::printf("%zu\t%zu\t%zu\t%zu\t%d\t%llu\t%llu\t%.3f\t%.3f\t%.3f\t%.3f\n", n, m, k, queries.size(), bad, (unsigned long long)reads, (unsigned long long)or_reads,
					double(reads) / double(or_reads), std::exp(log_ratio / double(queries.size())), sum_m * 1e3, sum_or * 1e3);
				std::fflush(stdout);
			}
		}
	}
	std::printf("# total %.1f s, %d mismatches\n", std::chrono::duration<double>(clock_type::now() - t0).count(), mismatches);
	return mismatches ? 1 : 0;
}
