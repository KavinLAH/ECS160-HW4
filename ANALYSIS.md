# ECS 160 HW4 - Fuzzing `arith` with AFL++

## Machine Specs
I ran all three 30-minute fuzzing runs on the same laptop so the numbers are directly comparable:
- **CPU:** Apple M1 Pro (10 cores: 8 performance + 2 efficiency, ARM64)
- **RAM:** 16 GB (`17179869184` bytes)
- **OS:** macOS 26.6.2 (Darwin 25.6.0, Build `25G83`)
- **AFL++:** `++5.04a` (built from source with Homebrew LLVM 23.1.2, `LLVM-PCGUARD` mode)

## Results Overview (30-min runs)

| Config | Target / Flags | Total Execs | Throughput (execs/sec) | Coverage (edges) | Bitmap % | Saved Crashes | Unique Bugs |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| Part A (AFL++ + Dict) | `arith_partA` (`afl-cc`) | 1,960,161 | 1088.97 | 54 / 68 | 79.41% | 13 | 1 |
| Part B (AFL++ + Dict + ASAN/UBSAN) | `arith_partB` (`ASAN + UBSAN`) | 19,656 | 10.92 | 48 / 114 | 42.11% | 8 | 3 |
| Part C (AFL++ + Custom Mutator) | `arith_partB` (`AFL_CUSTOM_MUTATOR_ONLY=1`) | 19,655 | 10.92 | 46 / 114 | 40.35% | 10 | 3 (1 exclusive) |

## Part-by-Part Notes

### Part A: AFL++ + Dictionary
- **Seeds (`seeds/`):** 6 valid expressions covering single numbers, all 5 operators (`+`, `-`, `*`, `/`, `^`), floats, negatives, scientific notation (`1e2`), and nested parens.
- **Dictionary (`arith.dict`):** 30 tokens for the grammar (`(`, `)`, `+`, `-`, `*`, `/`, `^`), whitespace (`isspace`), and stuff `strtod()` / `arith_lib.c` care about (`0x`, `inf`, `nan`, `1e308`, `1e-308`, `64`, `2147483647`, etc.).
- **Takeaway:** Super fast (`1088.97 execs/sec`), hit `79.41%` coverage (`54 / 68` edges), and saved 13 crashes—though all 13 were the exact same `extra[32]` stack overflow in `main.c`.

### Part B: AFL++ + Dictionary + ASAN & UBSAN
- **Takeaway:** Hit `42.11%` coverage (`48 / 114` edges) and saved 8 crashes, which actually uncovered **3** distinct bugs instead of 1 because ASAN/UBSAN caught silent memory/UB bugs that didn't crash Part A.
- **Throughput vs. Part A:** Part B dropped to `10.92 execs/sec`—roughly **100x slower** than Part A (`1088.97 execs/sec`). That's because ASAN and UBSAN instrument loads, stores, array bounds, and arithmetic with runtime checks, and on macOS `fork()` + ASAN runtime initialization adds a lot of overhead per execution (~57 ms/exec vs. ~0.9 ms/exec in Part A).

### Part C: Grammar-Aware Custom Mutator
- **Mode:** I ran `AFL_CUSTOM_MUTATOR_ONLY=1` with `AFL_CUSTOM_MUTATOR_LIBRARY=/tmp/custom_mutator.dylib` on `arith_partB`. Since Part B only gets ~10.9 execs/sec on macOS, turning off AFL++'s built-in byte/bit flips kept it from wasting scarce execs on broken parentheses.
- **How `custom_mutator.c` works:**
  1. **Parse to AST:** Parses the input into a binary expression tree (`NODE_NUM` or `NODE_BINOP` for `+`, `-`, `*`, `/`, `^`). If an input doesn't parse, it falls back to generating a random valid AST so we don't waste an execution.
  2. **AST Mutations (1-3 per `afl_custom_fuzz` call):**
     - Swap a `NODE_BINOP`'s operator (`+`, `-`, `*`, `/`, `^`).
     - Swap `left` and `right` subtrees (good for non-commutative `-`, `/`, `^`).
     - Replace a `NODE_NUM` with edge-case values (`0`, `-0`, `64`, `65`, `1000000000`, `2147483647`, `9223372036854775807`, `1e308`, `inf`, `nan`, `0x10`, etc.) or a random int.
     - Wrap a node in `(node op leaf)` or `(leaf op node)` to grow expression depth/step count.
     - Collapse a `NODE_BINOP` to one of its children so inputs don't blow up in size.
     - Crossover: parse AFL++'s `add_buf` into a second AST and splice a random subtree into ours.
  3. **Serialize:** Prints the mutated AST back to `out_buf` with balanced parentheses.
- **Takeaway:** `10.92 execs/sec`, `40.35%` coverage (`46 / 114` edges), 10 saved crashes across 3 unique bugs—including a global buffer overflow in `arith_lib.c` that neither Part A nor Part B found.

---

## Analysis Questions

### 1) Machine specs
Apple M1 Pro (10 cores), 16 GB RAM, macOS 26.6.2 (same machine for all three runs).

### 2) Which configuration reached the most coverage, and why?
**Part A** reached the highest bitmap coverage at **79.41%** (`54 / 68` edges), vs. **42.11%** (`48 / 114`) for Part B and **40.35%** (`46 / 114`) for Part C.

Two things explain this:
1. **100x more executions:** At `1088.97 execs/sec`, Part A ran ~1.96 million test cases in 30 minutes compared to ~19,655 in Parts B and C, so it had way more chances to hit error paths and `strtod()` branches.
2. **Sanitizers inflate `total_edges`:** ASAN and UBSAN add extra instrumentation basic blocks for all the runtime sanitizer checks, bumping `total_edges` from `68` (Part A) to `114` (Parts B and C). Most of those extra sanitizer-failure edges aren't hit on normal inputs, which pushes the percentage down.

Comparing Part B and Part C directly (same 114-edge binary), Part B hit 2 more edges (`48` vs. `46`) because AFL++'s byte-level mutators produced more malformed inputs that hit parser error branches, while Part C stayed on valid expressions and went deeper into evaluation logic (like overflowing `steps[32]`).

### 3) Which configuration reached the highest throughput, and why?
**Part A** had the highest throughput at **1088.97 execs/sec**, compared to **10.92 execs/sec** for both Part B and Part C.

Part A doesn't have sanitizer instrumentation, so each forked child runs plain native code. In Parts B and C, ASAN + UBSAN add runtime checks everywhere and heavy sanitizer setup on every `fork()`, which makes it ~100x slower on macOS. Part C's AST mutator overhead is tiny compared to that bottleneck, so B and C ended up at the exact same `10.92 execs/sec`.

### 4) How many bugs did each configuration find? Describe them, and could you manually verify them?

Together, the three runs found **4 bugs**:

1. **Stack buffer overflow in `report_trailing()` (`main.c:16-22`)**
   - **What it is:** `char extra[32]` copies trailing characters in a `while` loop (`extra[i] = end[i]; i++;`) until `'\0'` or `'\n'` without checking `i < 31`. Any input with > 31 trailing characters after a valid expression overflows `extra[32]`.
   - **Found by:** Part A (all 13 crashes), Part B (6 crashes), Part C (1 crash, found during AFL++'s `trim` step).
   - **Manually verified?** **Yes.** `./arith_partA < crash_file` aborts with `SIGABRT` (`exit=134`), and `./arith_partB < crash_file` prints `runtime error: index 32 out of bounds for type 'char[32]'`.

2. **Off-by-one stack buffer overflow in `main()` (`main.c:27-29`)**
   - **What it is:** `size_t n = fread(input, 1, sizeof(input), stdin); input[n] = '\0';`. If `stdin` has >= 4096 bytes, `fread` returns `4096` and `input[4096] = '\0'` writes 1 byte past `char input[4096]`.
   - **Found by:** Part B only (`id:000006`, 8850 bytes).
   - **Manually verified?** **Yes (with sanitizers).** `./arith_partB < crash_file` reports `runtime error: index 4096 out of bounds for type 'char[4096]'`. On `arith_partA` without sanitizers, the 1-byte stack overwrite doesn't crash and just exits `1`.

3. **Signed integer overflow in `ipow()` (`arith_lib.c:22-26`)**
   - **What it is:** For `^`, `arith_lib.c` calls `ipow((long long)left, (int)right)` when `|left| <= 1e9` and `0 <= right <= 64`. `ipow()` multiplies `r *= base` in a loop with no overflow check, causing signed `long long` overflow (UB) on inputs like `(2e2^10)` or `((0x10^42)^0)`.
   - **Found by:** Part B (1 crash: `(2e2^10)`) and Part C (8 crashes, first one in just 25 execs).
   - **Manually verified?** **Yes (with UBSAN).** `./arith_partB < crash_file` prints `arith_lib.c:24:23: runtime error: signed integer overflow`. On `arith_partA`, it doesn't crash—it silently wraps around and prints the wrong answer (e.g., `2.12364683828e+18` for `(200^10)`, `exit=0`).

4. **Global buffer overflow in `steps[MAX_STEPS]` (`arith_lib.c:9-12, 78`)**
   - **What it is:** `MAX_DEPTH` is `64`, but `steps` only has `MAX_STEPS = 32` slots (`static struct arith_step steps[32]`). `parse()` does `steps[nsteps++] = ...` without checking `nsteps < MAX_STEPS`, so any valid expression with > 32 binary operations overflows the global `steps` array.
   - **Found by:** **Part C only** (`id:000009`, a 275-byte valid deeply nested expression). Part A and Part B didn't find this in 30 minutes because byte-level mutations almost never build > 32 balanced parenthesized operations.
   - **Manually verified?** **Yes (with UBSAN).** `./arith_partB < crash_file` prints `arith_lib.c:78:5: runtime error: index 32 out of bounds for type 'struct arith_step[32]'`. On `arith_partA`, it corrupts adjacent globals without crashing (`exit=1`).
