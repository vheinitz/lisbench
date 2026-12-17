# lisbench – test concept

Written 2026-10-25 by Claude Code for Valentin Heinitz (request: "Dann
features, dann tests …").

## 1. Principles

- Every protocol rule has a test that fails when the rule is broken.
- No sleeping: the link is a state machine without I/O; tests drive it with a
  simulated clock and deliver timer expiries explicitly.
- Test data is synthetic or from public manuals with source; never captures
  from customer sites.
- Invariants are checked twice: in randomised Catch2 tests (every build) and
  in libFuzzer targets (CI, 60 s each).

## 2. Core (v0.1)

| Area | Test | File |
|---|---|---|
| Checksum | values computed outside the code base | test_lis01_frame.cpp |
| Framing | property over record lengths 0–2000: texts concatenate to the input, ETX only on the last frame, ≤ 247 bytes, checksums verify, numbers modulo 8 | test_lis01_frame.cpp |
| Framing | 240-byte record is one ETX frame; wrap 7→0; malformed frames give the exact error | test_lis01_frame.cpp |
| Capture | deframe drops retransmissions, reports corruption | test_lis01_frame.cpp |
| Link | delivery, multi-frame records, queue order, contention, busy NAK, six attempts then EOT, reply timeout then EOT, stale timers, interrupt request, disconnect/resume, cancel, receiver NAK on checksum and frame number, duplicate frame, receive timeout | test_lis01_link.cpp |
| Link | lossy wire, 200 seeds: drops and bit errors in both directions; each message reported exactly once, nothing corrupted accepted, both sides end neutral | test_lis01_link.cpp |
| Codec | every code point U+0000–U+00FF in every mode; hex escapes carry bytes; outside Latin-1; strict vs. lenient escapes; invalid UTF-8 | test_lis02_codec.cpp |
| Records | split, serialize, trailing empty fields, type not assignable, field table | test_lis02_message.cpp |
| Validation | hierarchy, sequence per parent, missing L, record before H, multi-message transfer | test_lis02_message.cpp |
| Builder | numbering, refusal of misplaced records | test_lis02_message.cpp |
| Corpus | valid files validate, invalid files are caught, parse/serialize and frame/deframe round trips | test_corpus.cpp |
| Robustness | randomised parse→serialize→parse, deframe→frame→deframe, garbage into a sending link | test_robustness.cpp |

Limit of the standard, documented in the lossy-wire test: two bit errors in
one frame can cancel out in the modulo-256 checksum. The test injects at most
one error per frame.

## 3. Simulator (v0.2)

| Area | Test | File |
|---|---|---|
| Endpoints | URI parsing incl. serial options, error cases, printing | test_io.cpp |
| Faults | nth/every selection, ACK→NAK, corrupted frame fails only its checksum, delay | test_io.cpp |
| Scenarios | full YAML scenario, durations, errors with line numbers | test_scenario.cpp |
| End to end | instrument ↔ LIS over TCP: upload, query answered, refused and corrupted frames repeated, dropped ACK → timeout, six NAKs → rejected | test_sim_e2e.cpp |
| End to end | instrument ↔ LIS over two serial ports joined by pseudo terminals (Linux) | test_serial_e2e.cpp |

## 4. Monitor (v0.3)

| Area | Test | File |
|---|---|---|
| Decoder | handshake, frames, records, noise in wire order, byte by byte; retransmission, bad frame, EOT inside a record, unfinished frame | test_lis01_decoder.cpp |
| Watches | parsing and errors; numeric vs. text comparison, components, whole fields, regex, contains, other record types | test_watch.cpp |
| Monitor | normal transfer with reply times and a watch hit, visibility per verbosity; aborted transfer without L, NAK, slow reply; capture line round trip | test_monitor.cpp |
| End to end | instrument sim → relay with monitor → LIS sim over TCP, a corrupted frame on the way; statistics on both sides | test_monitor_e2e.cpp |

A session fed directly and the same session written to capture lines and
read back give identical output (test_monitor.cpp); checked by hand as well
with a live session and `monitor --replay`.

## 5. Bridges (v0.4)

| Area | Test | File |
|---|---|---|
| Relay | 200 kB random bytes each way, written in random pieces, arrive unchanged; byte counts reported per side | test_bridge_e2e.cpp |

## 6. Mapper (v0.5)

Against an in-memory SQLite database (test_mapper.cpp), numbered as in
features.md §5:

| § 5 | Test |
|---|---|
| 1 | named scopes: an inner `id` does not hide the outer one; missing column and NULL are errors with line, `?` makes them optional |
| 2 | a record outside the hierarchy aborts with its line |
| 3 | database and configuration values with `|` and `^` are escaped; unterminated placeholder is an error; a value that looks like a placeholder is not resolved again |
| 4 | an injected `' OR '1'='1` matches nothing (bound parameter); unbound parameter is an error |
| 5 | mapping file with BOM; non-ASCII from the database encoded per text options |
| 6 | `skip_if_empty` drops the comment without note, constants do not count |
| 7 | `${now}` is 14 digits local time |
| 8, 9 | checked with the CLI by hand: pattern without `{unique}` rejected before start, temp + rename, on_success after delivery, on_failure with the error text when the LIS is unreachable |

## 7. Instrument on a microcontroller (v0.6)

`devsim/LisDevice` against `lis01::Link` (role computer) on a simulated wire
and clock (test_devsim.cpp): delivery with a two-frame record; a record above
`LISDEV_RECORD_MAX` is refused before anything is sent; one corrupted frame
is repeated; six refusals end with rejected; no answer gives timeout after
15 s; transfer from the LIS received record by record, including a
multi-frame record; contention: the instrument goes first, the LIS's
message follows. CI compiles both sketches with all warnings.

## 8. Conformance test suite (v0.6.5)

test_conform.cpp runs the whole suite over TCP with short, proportionate
timing against four IUTs: lisbench's own LIS (sim, answering queries) and
own instrument (io::Session sending in a loop) must pass all 14 cases;
devsim/LisDevice, driven like the sketch's loop(), must pass all 14 cases; a
receiver that acknowledges every frame must fail TR02 and TR03, get only a
note for TR07 (a "should") and leave the TS cases inconclusive. Verdict
helpers (95 % rule, upper bound) and the report format are tested directly.

## 9. Web UI (v0.7.0)

test_web.cpp: request parser fed byte by byte; malformed requests and limits
give 400/413/431/501; responses and SSE framing; the server over real sockets
(routes, files, 404/405/500/400, two event streams both receiving one event).
test_webapp.cpp drives the API as the browser does, with live events: a
monitor between an instrument simulator and a LIS with a watch and a saved
capture; the capture listed and replayed; a conformance run against the LIS;
`../` in file names, non-object bodies, bad watches and a second start are
refused. The script is type-checked by `tsc --strict` in CI. Manually in
Chrome: conformance (14 pass), monitor with watch, capture view.

## 10. Sessions (v0.8)

test_session.cpp: catalogue and session files (read, written back, every
kind of error with its line, no URIs); order book: host query to final,
corrections, batch orders and cancellation, unknown specimens (O-26 = Y or
header only), every unsolicited policy, state saved and restored; instrument
model: specimen IDs, Q, tests from the answer, stable results; both models
together without a wire. Session manager on one event loop: one LIS answers
a host query through to final, an unknown specimen gets no order, an
unsolicited result is kept for review on a second LIS, a port conflict is
refused, the order book survives the run; a serial link (pty) opens and
stays open. In Chrome: sessions created in the editor, orders added in the
LIS tab, results shown live. On the Uno (host-query build): Q, O, R to final
and a skipped specimen without an order.

## 10a. Rule-based scenarios

test_rules.cpp: wrong scenario files are refused with a reason; the example
files are valid; every reaction over a TCP connection against a correct
partner (requests ignored and refused, frames refused, lost, late, damaged,
oversized, message broken off, connection cut on connecting and in a
message, queries unanswered, answered late and with other records); the
counts in the report; `times: 0`; a reset, a stop and a new scenario end the
old one. test_webapp.cpp: activating from a file and from the request,
waiting for the report, wrong requests.

## 11. Later releases

- hardware-in-the-loop job on a self-hosted runner: Arduino/ESP32 simulator
  ↔ monitor on a Raspberry Pi, 24 h.

## 12. Tooling in CI

GCC 13 and 14, Clang 19, MSVC 2022 with warnings as errors; ASan + UBSan;
clang-tidy 19 (`bugprone`, `cppcoreguidelines`, `modernize`, `performance`,
`readability`, exceptions listed in `.clang-tidy`); clang-format check;
three libFuzzer targets.
