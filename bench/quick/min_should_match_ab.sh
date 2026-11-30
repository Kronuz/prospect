#!/bin/bash
# The minimum-match disjunction's numbers, one strict job (docs/mechanisms/query-operators.md):
#   1. the OR at m = 1, base against head: quick/ab.sh over the synthetic corpus's queries and
#      terms (prospect_engine bench, TOP_10 TOP_1000 COUNT), scored by quick/ab.py;
#   2. m from 1 to n at head: min_should_match_bench (top k against the exhaustive result,
#      postings read against the OR's, time against the OR's).
#
#   min_should_match_ab.sh build BASE HEAD            Release builds in each checkout's build-msm
#   min_should_match_ab.sh run OUT BASE HEAD [DOCS]   DOCS: the synthetic corpus's size (200000)
set -eu
step=$1
case "$step" in
build)
	base=$2 head=$3
	for side in "$base" "$head"; do
		mkdir -p "$side/build-msm"
		cmake -G Ninja -S "$side" -B "$side/build-msm" -DCMAKE_BUILD_TYPE=Release > "$side/build-msm/configure.log" 2>&1
	done
	cmake --build "$base/build-msm" -j4 --target prospect_engine
	cmake --build "$head/build-msm" -j4 --target prospect_engine min_should_match_bench
	;;
run)
	out=$2 base=$3 head=$4 docs=${5:-200000}
	mkdir -p "$out"
	stamp() { echo "$(date +%T) $*" | tee -a "$out/times.txt"; }
	stamp "start: base $(git -C "$base" rev-parse --short HEAD), head $(git -C "$head" rev-parse --short HEAD), $docs documents"
	file "$base/build-msm/prospect_engine" "$head/build-msm/prospect_engine" | tee -a "$out/times.txt"
	python3 "$head/bench/quick/synth_corpus.py" "$out/corpus" "$docs"
	stamp "corpus written"
	rm -rf "$out/index"
	"$base/build-msm/prospect_engine" index "$out/index" < "$out/corpus/corpus.json" > /dev/null
	stamp "indexed by base"
	QUERIES="$out/corpus/queries.txt" TERMS="$out/corpus/terms.txt" \
		"$head/bench/quick/ab.sh" "$out/ab" "$base/build-msm/prospect_engine" "$out/index" "$head/build-msm/prospect_engine" "$out/index" "${ROUNDS:-4}" "${RUNS:-3}" "TOP_10 TOP_1000 COUNT"
	stamp "OR A/B done (a = base, b = head)"
	python3 "$head/bench/quick/ab.py" "$out/ab" | tee "$out/ab.txt"
	"$head/build-msm/min_should_match_bench" "$out/corpus/corpus.json" "$docs" "${QUERIES_PER_N:-20}" "${BENCH_RUNS:-5}" | tee "$out/msm.tsv"
	stamp "minimum-match bench done"
	;;
*)
	echo "usage: $0 build BASE HEAD | run OUT BASE HEAD [DOCS]" >&2
	exit 2
	;;
esac
