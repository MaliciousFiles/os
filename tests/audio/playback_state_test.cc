#include "async/async.h"
#include "filesystem/ext2.h"
#include "io/audio_user_io.h"
#include "io/playback_state.h"
#include "kernel_main.h"
#include "lib/handle_queue.h"
#include "lib/print.h"
#include "machine/machine.h"
#include "memory/physmem.h"
#include "memory/vmm.h"
#include "structures/ccb.h"
#include "structures/pcb.h"
#include "system_main.h"

// The normal kernel_main owns this global. These tests do not mount a filesystem.
namespace impl {
StrongRef<Ext2> fs;
StrongRef<AC97Driver> ac97;
}

namespace {
unsigned checks = 0;
unsigned failures = 0;

void check_equal(const char *name, int64_t actual, int64_t expected) {
  ++checks;
  if (actual != expected) {
    ++failures;
    KPRINT("[playback-state] FAIL ?: actual=? expected=?\n", name, Dec(actual),
           Dec(expected));
  }
}

void check(const char *name, bool condition) {
  check_equal(name, condition, true);
}

sync<void> fresh_state() {
  KPRINT("[playback-state] CASE fresh state is empty and grants full capacity\n");
  PlaybackState state;
  const auto initial = state.snapshot();
  check("fresh phase is ACCEPTING", initial.phase == PlaybackState::Phase::ACCEPTING);
  check_equal("fresh capacity", initial.capacity_frames, 4096);
  check_equal("fresh reserved_frames", initial.reserved_frames, 0);
  const auto granted = co_await state.reserve(initial.generation, 4096);
  check_equal("fresh full-capacity grant", granted, 4096);
  check_equal("fresh full snapshot", state.snapshot().reserved_frames, 4096);
  if (granted > 0)
    check("release fresh grant", state.release(initial.generation, granted));
  check_equal("fresh empty after release", state.snapshot().reserved_frames, 0);
}

bool prepare_empty(PlaybackState &state) {
  // Give the reservation cases an independent empty stream. No test owns DMA.
  state.stop();
  const bool rearmed = state.rearm_after_quiesce();
  check("setup stop/rearm succeeds", rearmed);
  const auto current = state.snapshot();
  check("setup is ACCEPTING", current.phase == PlaybackState::Phase::ACCEPTING);
  check_equal("setup is empty", current.reserved_frames, 0);
  return rearmed && current.phase == PlaybackState::Phase::ACCEPTING &&
         current.reserved_frames == 0;
}

sync<void> partial_grants() {
  KPRINT("[playback-state] CASE zero, partial, and oversized reservations\n");
  PlaybackState state;
  if (!prepare_empty(state))
    co_return;
  const auto generation = state.snapshot().generation;
  check_equal("zero request", co_await state.reserve(generation, 0), 0);
  check_equal("zero request leaves capacity empty", state.snapshot().reserved_frames, 0);
  check_equal("first reservation", co_await state.reserve(generation, 1000), 1000);
  check_equal("first reservation snapshot", state.snapshot().reserved_frames, 1000);
  check_equal("partial grant uses remaining capacity",
              co_await state.reserve(generation, 3500), 3096);
  check_equal("partial grant fills capacity", state.snapshot().reserved_frames, 4096);
  check("partial grant keeps generation", state.snapshot().generation == generation);
  check("release first reservation", state.release(generation, 1000));
  check_equal("release reduces reservations", state.snapshot().reserved_frames, 3096);
  check("over-release is rejected", !state.release(generation, 3097));
  check_equal("over-release leaves reservations unchanged", state.snapshot().reserved_frames, 3096);
  check("release partial reservation", state.release(generation, 3096));
  check_equal("all reservations released", state.snapshot().reserved_frames, 0);
  check_equal("oversized request is bounded", co_await state.reserve(generation, UINT32_MAX), 4096);
  check("release oversized grant", state.release(generation, 4096));
  check_equal("oversized grant cleanup", state.snapshot().reserved_frames, 0);
}

sync<void> release_wakes_waiter() {
  KPRINT("[playback-state] CASE full capacity suspends and release wakes a partial grant\n");
  PlaybackState state;
  if (!prepare_empty(state))
    co_return;
  const auto generation = state.snapshot().generation;
  check_equal("fill before release wait", co_await state.reserve(generation, 4096), 4096);
  auto pending = state.reserve(generation, 17);
  check("full reservation actually suspends", !pending.await_ready());
  check_equal("zero request succeeds while full", co_await state.reserve(generation, 0), 0);
  check("zero request does not unblock writer", !pending.await_ready());
  check("invalid release while full is rejected", !state.release(generation, 4097));
  check("invalid release does not unblock writer", !pending.await_ready());
  check("zero release is valid", state.release(generation, 0));
  check("zero release does not unblock writer", !pending.await_ready());
  check("consumer releases eleven frames", state.release(generation, 11));
  check_equal("released capacity wakes partial reservation", co_await pending, 11);
  check_equal("woken writer consumes only available capacity", state.snapshot().reserved_frames, 4096);
  check("release wait cleanup", state.release(generation, 4096));
  check_equal("release wait ends empty", state.snapshot().reserved_frames, 0);
}

sync<void> stop_cancels_waiters() {
  KPRINT("[playback-state] CASE stop wakes all writers with EPIPE\n");
  PlaybackState state;
  if (!prepare_empty(state))
    co_return;
  const auto generation = state.snapshot().generation;
  check_equal("fill before stop", co_await state.reserve(generation, 4096), 4096);
  auto first = state.reserve(generation, 1);
  auto second = state.reserve(generation, 3);
  check("first stop waiter suspends", !first.await_ready());
  check("second stop waiter suspends", !second.await_ready());
  state.stop();
  check("stop changes phase", state.snapshot().phase == PlaybackState::Phase::STOPPED);
  check_equal("stop retains outstanding reservations", state.snapshot().reserved_frames, 4096);
  state.stop();
  check("repeated stop keeps phase", state.snapshot().phase == PlaybackState::Phase::STOPPED);
  check("stop keeps generation", state.snapshot().generation == generation);
  check_equal("first stopped waiter", co_await first, Syscall::EPIPE);
  check_equal("second stopped waiter", co_await second, Syscall::EPIPE);
  check_equal("new nonzero reservation after stop", co_await state.reserve(generation, 1), Syscall::EPIPE);
  check_equal("zero reservation after stop", co_await state.reserve(generation, 0), 0);
  check("failure cannot override stopped stream", !state.fail(generation));
  check("release remains valid after stop", state.release(generation, 4096));
  check_equal("stopped stream cleanup", state.snapshot().reserved_frames, 0);
}

sync<void> failure_cancels_waiters() {
  KPRINT("[playback-state] CASE failure wakes all writers with ENODEV\n");
  PlaybackState state;
  if (!prepare_empty(state))
    co_return;
  const auto generation = state.snapshot().generation;
  check_equal("fill before failure", co_await state.reserve(generation, 4096), 4096);
  auto first = state.reserve(generation, 1);
  auto second = state.reserve(generation, 9);
  check("first failure waiter suspends", !first.await_ready());
  check("second failure waiter suspends", !second.await_ready());
  check("wrong-generation failure is rejected", !state.fail(generation - 1));
  check("rejected failure keeps ACCEPTING", state.snapshot().phase == PlaybackState::Phase::ACCEPTING);
  check("rejected failure leaves first blocked", !first.await_ready());
  check("rejected failure leaves second blocked", !second.await_ready());
  check("current generation can fail", state.fail(generation));
  check("failure changes phase", state.snapshot().phase == PlaybackState::Phase::FAILED);
  check_equal("failure retains reservations", state.snapshot().reserved_frames, 4096);
  check_equal("first failed waiter", co_await first, Syscall::ENODEV);
  check_equal("second failed waiter", co_await second, Syscall::ENODEV);
  check_equal("new nonzero reservation after failure", co_await state.reserve(generation, 1), Syscall::ENODEV);
  check_equal("zero reservation after failure", co_await state.reserve(generation, 0), 0);
  check("repeated failure is rejected", !state.fail(generation));
  state.stop();
  check("stop preserves FAILED", state.snapshot().phase == PlaybackState::Phase::FAILED);
  check("failed stream cannot rearm", !state.rearm_after_quiesce());
  check("failed rearm keeps generation", state.snapshot().generation == generation);
  check("release remains valid after failure", state.release(generation, 4096));
  check_equal("failed stream cleanup", state.snapshot().reserved_frames, 0);
}

sync<void> rearm_isolates_generations() {
  KPRINT("[playback-state] CASE rearm resets capacity and rejects stale operations\n");
  PlaybackState state;
  if (!prepare_empty(state))
    co_return;
  const auto old_generation = state.snapshot().generation;
  check("active stream cannot rearm", !state.rearm_after_quiesce());
  check("rejected active rearm keeps generation", state.snapshot().generation == old_generation);
  check_equal("reserve old stream storage", co_await state.reserve(old_generation, 128), 128);
  state.stop();
  check_equal("stop alone does not retire storage", state.snapshot().reserved_frames, 128);
  check("quiesced stopped stream can rearm", state.rearm_after_quiesce());
  const auto current = state.snapshot();
  check("rearm advances generation once", current.generation == old_generation + 1);
  check("rearm accepts new reservations", current.phase == PlaybackState::Phase::ACCEPTING);
  check_equal("rearm resets reserved frames", current.reserved_frames, 0);
  check_equal("rearm preserves capacity", current.capacity_frames, 4096);
  check_equal("new generation reservation", co_await state.reserve(current.generation, 64), 64);
  // One frame is within the new reservation: rejection must be due to generation.
  check("stale release is rejected", !state.release(old_generation, 1));
  check("stale zero release is rejected", !state.release(old_generation, 0));
  check_equal("stale release leaves new storage intact", state.snapshot().reserved_frames, 64);
  check("stale failure is rejected", !state.fail(old_generation));
  check("stale failure leaves new stream ACCEPTING", state.snapshot().phase == PlaybackState::Phase::ACCEPTING);
  check_equal("old writer with available capacity", co_await state.reserve(old_generation, 1), Syscall::EPIPE);
  check("new generation over-release is rejected", !state.release(current.generation, 65));
  check_equal("rejected operations preserve new reservation", state.snapshot().reserved_frames, 64);
  check("release new generation reservation", state.release(current.generation, 64));
  check_equal("generation isolation cleanup", state.snapshot().reserved_frames, 0);
}

sync<void> rearm_with_old_waiter() {
  KPRINT("[playback-state] CASE old waiter cannot reserve after stop and rearm\n");
  PlaybackState state;
  if (!prepare_empty(state))
    co_return;
  const auto old_generation = state.snapshot().generation;
  check_equal("fill before waiter rearm", co_await state.reserve(old_generation, 4096), 4096);
  auto pending = state.reserve(old_generation, 1);
  check("old generation writer suspends", !pending.await_ready());
  state.stop();
  // On SMP=1 the waiter is runnable but cannot resume until we yield below.
  // On SMP=4 either side of the stop/rearm race must still return EPIPE.
  check("rearm while owning old waiter", state.rearm_after_quiesce());
  const auto current = state.snapshot();
  check("waiter rearm advances generation", current.generation == old_generation + 1);
  check_equal("waiter rearm is empty", current.reserved_frames, 0);
  check_equal("new writer after waiter rearm", co_await state.reserve(current.generation, 123), 123);
  // Await even if the old operation is already in the scheduler's ready queue.
  check_equal("old waiter returns EPIPE across rearm", co_await pending, Syscall::EPIPE);
  check_equal("old waiter cannot consume new capacity", state.snapshot().reserved_frames, 123);
  check("old completion after waiter rearm rejected", !state.release(old_generation, 1));
  check_equal("old completion preserves new capacity", state.snapshot().reserved_frames, 123);
  check("release new writer after waiter rearm", state.release(current.generation, 123));
  check_equal("waiter rearm cleanup", state.snapshot().reserved_frames, 0);
  check_equal("refill new generation", co_await state.reserve(current.generation, 4096), 4096);
  check_equal("old writer rejects immediately even while full",
              co_await state.reserve(old_generation, 1), Syscall::EPIPE);
  check("final new generation release", state.release(current.generation, 4096));
  check_equal("final generation is empty", state.snapshot().reserved_frames, 0);
}
using PCMFrame = PlaybackState::PCMFrame;
using ConsumerBuffer = PlaybackState::ConsumerBuffer;
constexpr uint32_t period_frames = PlaybackState::FRAMES_PER_PERIOD;
constexpr uint32_t period_count = PlaybackState::PERIOD_COUNT;
constexpr int64_t period_bytes = period_frames * sizeof(PCMFrame);

PCMFrame sample(uint32_t tag, uint32_t index) {
  return {static_cast<int16_t>(tag * 137 + index * 3),
          static_cast<int16_t>(-static_cast<int32_t>(tag * 83 + index * 5))};
}

void fill_period(PCMFrame *source, uint32_t tag) {
  for (uint32_t i = 0; i < period_frames; ++i)
    source[i] = sample(tag, i);
}

bool matches_frames(const ConsumerBuffer &buffer, uint32_t tag,
                    uint32_t frame_count, uint32_t first_index = 0) {
  if (buffer.data == nullptr || frame_count > period_frames ||
      buffer.frame_count != frame_count)
    return false;
  for (uint32_t i = 0; i < frame_count; ++i) {
    const auto expected = sample(tag, first_index + i);
    if (buffer.data[i].left != expected.left ||
        buffer.data[i].right != expected.right)
      return false;
  }
  return true;
}

bool matches_period(const ConsumerBuffer &buffer, uint32_t tag) {
  return matches_frames(buffer, tag, period_frames);
}

sync<void> buffered_copy_and_consume() {
  KPRINT("[playback-state] CASE buffered write copies a complete PCM period\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  check_equal("null PCM source is rejected",
              co_await state.write_period(generation, nullptr), Syscall::EINVAL);
  check_equal("null source does not reserve capacity", state.snapshot().reserved_frames, 0);
  ConsumerBuffer empty;
  check("fresh buffered queue is empty", !state.try_take_ready(empty));
  fill_period(source, 1);
  check_equal("buffered write returns full period bytes",
              co_await state.write_period(generation, source), period_bytes);
  fill_period(source, 2);
  check_equal("ready period holds capacity", state.snapshot().reserved_frames, period_frames);
  ConsumerBuffer buffer;
  const bool taken = state.try_take_ready(buffer);
  check("copied period is ready", taken);
  if (taken) {
    check("consumer data pointer is nonnull", buffer.data != nullptr);
    check_equal("consumer receives a full period", buffer.frame_count, period_frames);
    check("all stereo frames survive source overwrite", matches_period(buffer, 1));
    check("consumer ticket has current generation", buffer.ticket.gen == generation);
    check_equal("taking a period retains capacity", state.snapshot().reserved_frames, period_frames);
    check("consumer completes copied period", state.complete_period(buffer.ticket));
  }
  check_equal("completion releases period capacity", state.snapshot().reserved_frames, 0);
  check("consumed ready queue is empty", !state.try_take_ready(empty));
}

sync<void> byte_adapter_test() {
  KPRINT("[playback-state] CASE byte adapter copies unaligned PCM input\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  alignas(PCMFrame) unsigned char source[] = {
      0xAA,                   // Prefix, not audio.
      0x64, 0x00, 0x9C, 0xFF, // Left 100, right -100.
      0xC8, 0x00, 0x38, 0xFF  // Left 200, right -200.
  };

  check_equal("seven-byte request is rejected",
              co_await state.write_bytes(generation, source + 1, 7), Syscall::EINVAL);
  check_equal("invalid byte request reserves nothing", state.snapshot().reserved_frames, 0);
  check_equal("zero bytes permit null source",
              co_await state.write_bytes(generation, nullptr, 0), 0);
  check_equal("two byte-encoded frames return eight bytes",
              co_await state.write_bytes(generation, source + 1, 8), 8);

  for (uint32_t i = 1; i < sizeof(source); ++i)
    source[i] = 0;

  ConsumerBuffer buffer;
  const bool taken = state.try_take_ready(buffer);
  check("byte input produces ready audio", taken);
  if (taken) {
    check_equal("byte input contains two frames", buffer.frame_count, 2);
    const bool matches = buffer.data != nullptr && buffer.frame_count == 2 &&
                         buffer.data[0].left == 100 && buffer.data[0].right == -100 &&
                         buffer.data[1].left == 200 && buffer.data[1].right == -200;
    check("unaligned PCM bytes decode and survive source overwrite", matches);
    check("byte input completion succeeds", state.complete_period(buffer.ticket));
  }
  check_equal("byte input releases its storage", state.snapshot().reserved_frames, 0);
}

sync<void> variable_single_frame() {
  KPRINT("[playback-state] CASE one PCM frame is copied without exposing a full period\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source{100, -100};
  check_equal("single frame returns four bytes",
              co_await state.write_frames(generation, &source, 1), 4);
  source = {0, 0};
  check_equal("single frame owns a full storage slot", state.snapshot().reserved_frames, period_frames);

  ConsumerBuffer buffer;
  const bool taken = state.try_take_ready(buffer);
  check("single frame is ready", taken);
  if (taken) {
    check_equal("single frame consumer count", buffer.frame_count, 1);
    check("single frame is an owned copy",
          buffer.data != nullptr && buffer.frame_count == 1 &&
          buffer.data[0].left == 100 && buffer.data[0].right == -100);
    check_equal("taking a short period retains storage", state.snapshot().reserved_frames, period_frames);
    check("single frame completion succeeds", state.complete_period(buffer.ticket));
    check("single frame duplicate completion is rejected", !state.complete_period(buffer.ticket));
  }
  check_equal("single frame completion releases storage", state.snapshot().reserved_frames, 0);
  ConsumerBuffer empty;
  check("single frame leaves no additional ready audio", !state.try_take_ready(empty));
}

sync<bool> queue_periods(PlaybackState &state, uint64_t generation,
                        PCMFrame *source, uint32_t first_tag, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) {
    fill_period(source, first_tag + i);
    const auto written = co_await state.write_period(generation, source);
    check_equal("queued write returns full period bytes", written, period_bytes);
    if (written != period_bytes)
      co_return false;
  }
  co_return true;
}

bool take_period(PlaybackState &state, ConsumerBuffer &buffer, uint32_t tag) {
  const bool taken = state.try_take_ready(buffer);
  check("queued period can be taken", taken);
  if (taken) {
    check("queued period contains every expected frame", matches_period(buffer, tag));
    check("consumer ticket slot is in range", buffer.ticket.slot < period_count);
  }
  return taken;
}

sync<void> check_zero_and_null(PlaybackState &state, uint64_t generation,
                               const PCMFrame *source, const char *context) {
  KPRINT("[playback-state] zero/null inputs: ?\n", context);
  const auto before = state.snapshot();
  const PCMFrame *sources[] = {source, nullptr};
  for (const auto *input : sources) {
    auto zero = state.write_frames(generation, input, 0);
    const bool immediate = zero.await_ready();
    check("zero-frame write completes without blocking", immediate);
    if (!immediate)
      state.stop();
    check_equal("zero-frame write returns zero bytes", co_await zero, 0);
    const auto after = state.snapshot();
    check_equal("zero-frame write does not allocate storage", after.reserved_frames, before.reserved_frames);
    check("zero-frame write preserves phase", after.phase == before.phase);
    check("zero-frame write preserves generation", after.generation == before.generation);
  }
  auto invalid = state.write_frames(generation, nullptr, 1);
  const bool immediate = invalid.await_ready();
  check("nonzero null write completes without blocking", immediate);
  if (!immediate)
    state.stop();
  check_equal("nonzero null write returns EINVAL", co_await invalid, Syscall::EINVAL);
  const auto after = state.snapshot();
  check_equal("nonzero null write does not allocate storage", after.reserved_frames, before.reserved_frames);
  check("nonzero null write preserves phase", after.phase == before.phase);
  check("nonzero null write preserves generation", after.generation == before.generation);
}

sync<void> variable_zero_and_control_errors() {
  KPRINT("[playback-state] CASE zero/null variable writes precede capacity and control checks\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[17];
  for (uint32_t i = 0; i < 17; ++i)
    source[i] = sample(100, i);
  co_await check_zero_and_null(state, generation, source, "empty");
  ConsumerBuffer empty;
  check("empty zero/null writes queue no audio", !state.try_take_ready(empty));
  for (uint32_t i = 0; i < period_count; ++i) {
    const auto written = co_await state.write_frames(generation, source, 1);
    check_equal("zero-input full setup writes one frame", written, 4);
    if (written != 4)
      co_return;
  }
  check_equal("zero-input setup fills all storage slots", state.snapshot().reserved_frames, 4096);
  co_await check_zero_and_null(state, generation, source, "full");
  state.stop();
  co_await check_zero_and_null(state, generation, source, "stopped");
  check_equal("direct short write after stop returns EPIPE",
              co_await state.write_frames(generation, source, 17), Syscall::EPIPE);
  check_equal("stopped short write preserves ready storage", state.snapshot().reserved_frames, 4096);
  const bool rearmed = state.rearm_after_quiesce();
  check("zero-input ready-only state rearms", rearmed);
  if (!rearmed)
    co_return;
  const auto current = state.snapshot();
  check("zero-input rearm advances generation", current.generation == generation + 1);
  check_equal("zero-input rearm clears old storage", current.reserved_frames, 0);
  check("zero-input rearm discards old ready entries", !state.try_take_ready(empty));
  co_await check_zero_and_null(state, generation, source, "stale generation");
  check_equal("direct stale short write returns EPIPE",
              co_await state.write_frames(generation, source, 17), Syscall::EPIPE);
  check_equal("stale short write allocates no new storage", state.snapshot().reserved_frames, 0);
  const auto written = co_await state.write_frames(current.generation, source, 17);
  check_equal("rearmed variable write returns 68 bytes", written, 68);
  if (written != 68)
    co_return;
  ConsumerBuffer buffer;
  const bool taken = state.try_take_ready(buffer);
  check("rearmed short period is ready", taken);
  if (taken) {
    check_equal("rearmed slot uses the new valid count", buffer.frame_count, 17);
    check("rearmed short period contains new valid PCM", matches_frames(buffer, 100, 17));
    check("rearmed short period has current generation", buffer.ticket.gen == current.generation);
    check("rearmed short period completes", state.complete_period(buffer.ticket));
  }
  check_equal("rearmed short completion clears storage", state.snapshot().reserved_frames, 0);
  check("rearmed variable queue has no old entries", !state.try_take_ready(empty));
  check("variable stream can fail", state.fail(current.generation));
  co_await check_zero_and_null(state, current.generation, source, "failed");
  check_equal("direct short write after failure returns ENODEV",
              co_await state.write_frames(current.generation, source, 17), Syscall::ENODEV);
  check_equal("failed short write allocates no storage", state.snapshot().reserved_frames, 0);
  check("zero and invalid inputs preserve FAILED", state.snapshot().phase == PlaybackState::Phase::FAILED);
}

sync<void> variable_short_completion_wakes_writer() {
  KPRINT("[playback-state] CASE four short consumer leases block a one-frame writer until completion\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[17];
  ConsumerBuffer held[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    for (uint32_t j = 0; j < 17; ++j)
      source[j] = sample(110 + i, j);
    const auto written = co_await state.write_frames(generation, source, 17);
    check_equal("short lease setup returns 68 bytes", written, 68);
    if (written != 68)
      co_return;
    const bool taken = state.try_take_ready(held[i]);
    check("short lease setup can take ready data", taken);
    if (!taken)
      co_return;
    check_equal("short consumer receives 17 valid frames", held[i].frame_count, 17);
    check("short consumer receives its own PCM copy", matches_frames(held[i], 110 + i, 17));
    check_equal("taking short periods retains whole slots",
                state.snapshot().reserved_frames, (i + 1) * period_frames);
  }
  PCMFrame single = sample(114, 0);
  auto pending = state.write_frames(generation, &single, 1);
  check("four short consumer-owned periods suspend one-frame writer", !pending.await_ready());
  ConsumerBuffer empty;
  check("short consumer leases are not ready again", !state.try_take_ready(empty));
  co_await check_zero_and_null(state, generation, &single, "four short consumer leases");
  check("zero and invalid inputs do not unblock one-frame writer", !pending.await_ready());
  check_equal("zero and invalid inputs retain all short leases", state.snapshot().reserved_frames, 4096);
  check("zero and invalid inputs queue no audio behind leases", !state.try_take_ready(empty));
  const bool completed = state.complete_period(held[2].ticket);
  check("one short consumer completion frees a whole slot", completed);
  // Settle the started writer even if the expected completion failed.
  if (!completed)
    state.stop();
  const auto written = co_await pending;
  check_equal("short completion wakes writer with exactly four bytes", written, 4);
  single = {0, 0};
  check_equal("woken one-frame writer occupies a whole slot", state.snapshot().reserved_frames, 4096);
  if (written == 4) {
    ConsumerBuffer next;
    const bool taken = state.try_take_ready(next);
    check("woken single frame is ready", taken);
    if (taken) {
      check_equal("woken writer publishes one valid frame", next.frame_count, 1);
      check("woken frame survives source overwrite", matches_frames(next, 114, 1));
      check("woken writer reuses the completed short slot", next.ticket.slot == held[2].ticket.slot);
      check("woken single-frame consumer completes", state.complete_period(next.ticket));
    }
  }
  for (uint32_t i = 0; i < period_count; ++i) {
    if (i == 2 && completed)
      continue;
    check("woken one-frame writer preserves other short leases", matches_frames(held[i], 110 + i, 17));
    check("remaining short consumer completes", state.complete_period(held[i].ticket));
  }
  check_equal("short-writer wakeup cleanup is empty", state.snapshot().reserved_frames, 0);
  check("short-writer wakeup leaves no extra ready audio", !state.try_take_ready(empty));
}

sync<void> variable_mixed_fifo() {
  KPRINT("[playback-state] CASE mixed frame counts preserve FIFO and reserve whole slots\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  const uint32_t counts[] = {1, 17, 200, period_frames};
  PCMFrame source[period_frames];
  for (uint32_t i = 0; i < period_count; ++i) {
    fill_period(source, 70 + i);
    const auto written = co_await state.write_frames(generation, source, counts[i]);
    check_equal("mixed write returns valid PCM bytes", written, counts[i] * sizeof(PCMFrame));
    if (written != static_cast<int64_t>(counts[i] * sizeof(PCMFrame)))
      co_return;
    check_equal("each mixed write reserves one whole slot",
                state.snapshot().reserved_frames, (i + 1) * period_frames);
  }
  fill_period(source, 74);

  ConsumerBuffer held[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    const bool taken = state.try_take_ready(held[i]);
    check("mixed FIFO entry is ready", taken);
    if (!taken)
      co_return;
    check_equal("mixed FIFO reports only valid frames", held[i].frame_count, counts[i]);
    check("mixed FIFO data survives source overwrite", matches_frames(held[i], 70 + i, counts[i]));
    check("mixed FIFO ticket has current generation", held[i].ticket.gen == generation);
    check_equal("taking mixed periods retains all storage", state.snapshot().reserved_frames, 4096);
  }
  ConsumerBuffer empty;
  check("mixed FIFO contains exactly four entries", !state.try_take_ready(empty));
  const uint32_t completion_order[] = {2, 0, 3, 1};
  for (uint32_t i = 0; i < period_count; ++i) {
    const auto index = completion_order[i];
    check("mixed lease stays valid until its completion",
          matches_frames(held[index], 70 + index, counts[index]));
    check("mixed consumer completes", state.complete_period(held[index].ticket));
    check_equal("mixed completion releases a whole slot",
                state.snapshot().reserved_frames, (period_count - i - 1) * period_frames);
  }
}

sync<void> variable_reuse_short_slot() {
  KPRINT("[playback-state] CASE full-period slot reuse exposes only the new short prefix\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 80, period_count))
    co_return;
  ConsumerBuffer held[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    if (!take_period(state, held[i], 80 + i))
      co_return;
  }
  const auto old_ticket = held[1].ticket;
  const bool completed = state.complete_period(old_ticket);
  check("release the full slot for a short replacement", completed);
  if (!completed)
    co_return;
  check_equal("short reuse frees exactly one storage slot", state.snapshot().reserved_frames, 3 * period_frames);
  fill_period(source, 84);
  const auto written = co_await state.write_frames(generation, source, 17);
  check_equal("short replacement returns 68 bytes", written, 68);
  if (written != 68)
    co_return;
  fill_period(source, 85);
  check_equal("short replacement refills a whole storage slot", state.snapshot().reserved_frames, 4096);
  ConsumerBuffer short_buffer;
  const bool taken = state.try_take_ready(short_buffer);
  check("short replacement is ready", taken);
  if (taken) {
    // Other slots remain leased, forcing reuse without reading the stale tail.
    check("short replacement reuses the full slot", short_buffer.ticket.slot == old_ticket.slot);
    check("short replacement advances slot sequence", short_buffer.ticket.seq != old_ticket.seq);
    check_equal("reused slot reports 17 valid frames, not 1024", short_buffer.frame_count, 17);
    check("reused slot contains only the expected valid prefix", matches_frames(short_buffer, 84, 17));
    check("old full-slot ticket cannot complete short replacement", !state.complete_period(old_ticket));
    check("short replacement completes", state.complete_period(short_buffer.ticket));
  }
  check_equal("short completion releases the whole replacement slot",
              state.snapshot().reserved_frames, 3 * period_frames);
  for (uint32_t i = 0; i < period_count; ++i) {
    if (i == 1)
      continue;
    check("short reuse preserves other full leases", matches_period(held[i], 80 + i));
    check("other full lease completes after short reuse", state.complete_period(held[i].ticket));
  }
  check_equal("short reuse cleanup is empty", state.snapshot().reserved_frames, 0);
  ConsumerBuffer empty;
  check("short reuse queues no stale tail period", !state.try_take_ready(empty));
}

sync<void> variable_oversized_retry() {
  KPRINT("[playback-state] CASE oversized PCM input returns one slot then retries in order\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  constexpr uint32_t source_frames = 2 * period_frames;
  PCMFrame source[source_frames];
  for (uint32_t i = 0; i < source_frames; ++i)
    source[i] = sample(90, i);
  const auto written = co_await state.write_frames(generation, source, source_frames);
  check_equal("2048-frame request accepts only 4096 bytes", written, period_bytes);
  if (written != period_bytes)
    co_return;
  check_equal("oversized request reserves exactly one slot", state.snapshot().reserved_frames, period_frames);
  const auto accepted_frames = static_cast<uint32_t>(written / sizeof(PCMFrame));
  check_equal("retry of remaining frames accepts 4096 bytes",
              co_await state.write_frames(generation, source + accepted_frames,
                                          source_frames - accepted_frames), period_bytes);
  check_equal("oversized retry reserves two slots", state.snapshot().reserved_frames, 2 * period_frames);
  for (uint32_t i = 0; i < source_frames; ++i)
    source[i] = sample(91, i);

  ConsumerBuffer held[2];
  for (uint32_t i = 0; i < 2; ++i) {
    const bool taken = state.try_take_ready(held[i]);
    check("oversized request or retry is ready", taken);
    if (!taken)
      co_return;
    check_equal("oversized request or retry has a full valid count", held[i].frame_count, period_frames);
    check("oversized retry preserves every frame in FIFO order",
          matches_frames(held[i], 90, period_frames, i * period_frames));
    check_equal("oversized FIFO take retains both slots", state.snapshot().reserved_frames, 2 * period_frames);
  }
  ConsumerBuffer empty;
  check("oversized request and retry produce only two entries", !state.try_take_ready(empty));
  for (uint32_t i = 0; i < 2; ++i) {
    check("oversized request or retry completes", state.complete_period(held[i].ticket));
    check_equal("oversized completion frees one slot", state.snapshot().reserved_frames, (1 - i) * period_frames);
  }
}

sync<void> buffered_completion_tickets() {
  KPRINT("[playback-state] CASE buffered completion validates the entire ticket\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 3, 1))
    co_return;
  ConsumerBuffer buffer;
  if (!take_period(state, buffer, 3))
    co_return;
  auto invalid = buffer.ticket;
  ++invalid.gen;
  check("wrong-generation completion is rejected", !state.complete_period(invalid));
  check_equal("wrong generation preserves capacity", state.snapshot().reserved_frames, period_frames);
  invalid = buffer.ticket;
  invalid.slot = period_count;
  check("out-of-range completion is rejected", !state.complete_period(invalid));
  check_equal("out-of-range slot preserves capacity", state.snapshot().reserved_frames, period_frames);
  invalid = buffer.ticket;
  ++invalid.seq;
  check("wrong-sequence completion is rejected", !state.complete_period(invalid));
  check_equal("wrong sequence preserves capacity", state.snapshot().reserved_frames, period_frames);
  check("invalid completions preserve PCM lease", matches_period(buffer, 3));
  check("original completion still succeeds", state.complete_period(buffer.ticket));
  check("duplicate completion is rejected", !state.complete_period(buffer.ticket));
  check_equal("duplicate completion leaves capacity empty", state.snapshot().reserved_frames, 0);
}

sync<void> buffered_fifo_wrap() {
  KPRINT("[playback-state] CASE buffered FIFO wraps despite out-of-order completions\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 10, period_count))
    co_return;
  ConsumerBuffer first;
  ConsumerBuffer second;
  if (!take_period(state, first, 10) || !take_period(state, second, 11))
    co_return;
  check_equal("FIFO takes retain full capacity", state.snapshot().reserved_frames, 4096);
  const bool second_completed = state.complete_period(second.ticket);
  check("complete second FIFO lease first", second_completed);
  if (!second_completed || !co_await queue_periods(state, generation, source, 14, 1))
    co_return;
  const bool first_completed = state.complete_period(first.ticket);
  check("complete first FIFO lease second", first_completed);
  if (!first_completed)
    co_return;
  if (!co_await queue_periods(state, generation, source, 15, 1))
    co_return;
  ConsumerBuffer wrapped[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    if (!take_period(state, wrapped[i], 12 + i))
      co_return;
  }
  ConsumerBuffer empty;
  check("wrapped FIFO has no extra entries", !state.try_take_ready(empty));
  check_equal("wrapped consumers retain full capacity", state.snapshot().reserved_frames, 4096);
  const uint32_t completion_order[] = {3, 1, 0, 2};
  for (uint32_t i = 0; i < period_count; ++i) {
    const auto index = completion_order[i];
    check("out-of-order FIFO lease data stays intact", matches_period(wrapped[index], 12 + index));
    check("out-of-order FIFO completion succeeds", state.complete_period(wrapped[index].ticket));
    check_equal("FIFO completion releases exactly one period",
                state.snapshot().reserved_frames, (period_count - i - 1) * period_frames);
  }
}

sync<void> buffered_sequence_aba() {
  KPRINT("[playback-state] CASE stale same-generation ticket cannot release a reused slot\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 20, period_count))
    co_return;
  ConsumerBuffer held[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    if (!take_period(state, held[i], 20 + i))
      co_return;
  }
  const auto stale = held[1].ticket;
  const bool released = state.complete_period(stale);
  check("release the only reusable slot", released);
  if (!released)
    co_return;
  check_equal("ABA setup frees exactly one period", state.snapshot().reserved_frames, 3 * period_frames);
  if (!co_await queue_periods(state, generation, source, 24, 1))
    co_return;
  check("stale completion cannot release a reused READY slot", !state.complete_period(stale));
  check_equal("stale READY completion preserves full capacity", state.snapshot().reserved_frames, 4096);
  ConsumerBuffer reused;
  if (!take_period(state, reused, 24))
    co_return;
  // All other slots are leased, so this must be the one slot just released.
  check("ABA test actually reuses the old slot", reused.ticket.slot == stale.slot);
  check("ABA reuse stays in the same generation", reused.ticket.gen == stale.gen);
  check("ABA reuse changes the sequence", reused.ticket.seq != stale.seq);
  check("stale completion cannot release reused CONSUMER_OWNED slot",
        !state.complete_period(stale));
  check_equal("stale owned completion preserves full capacity", state.snapshot().reserved_frames, 4096);
  check("stale completion preserves reused PCM data", matches_period(reused, 24));
  check("current reused-slot completion succeeds", state.complete_period(reused.ticket));
  for (uint32_t i = 0; i < period_count; ++i) {
    if (i == 1)
      continue;
    check("ABA preserves other consumer data", matches_period(held[i], 20 + i));
    check("ABA other consumer completes", state.complete_period(held[i].ticket));
  }
  check_equal("ABA case releases all capacity", state.snapshot().reserved_frames, 0);
}

sync<void> buffered_completion_wakes_writer() {
  KPRINT("[playback-state] CASE consumer leases block a buffered writer until completion\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 30, period_count))
    co_return;
  ConsumerBuffer held[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    if (!take_period(state, held[i], 30 + i))
      co_return;
    check_equal("taking alone does not free buffered capacity", state.snapshot().reserved_frames, 4096);
  }
  fill_period(source, 34);
  auto pending = state.write_period(generation, source);
  check("four consumer-owned periods actually suspend writer", !pending.await_ready());
  ConsumerBuffer empty;
  check("leased periods are not ready again", !state.try_take_ready(empty));
  check("empty take does not unblock buffered writer", !pending.await_ready());
  const bool completed = state.complete_period(held[2].ticket);
  check("one consumer completion frees a buffered slot", completed);
  // Always settle the started writer, even if completion unexpectedly failed.
  if (!completed)
    state.stop();
  const auto written = co_await pending;
  check_equal("completion wakes a full-period buffered write", written, period_bytes);
  check_equal("woken buffered writer refills capacity", state.snapshot().reserved_frames, 4096);
  if (written == period_bytes) {
    ConsumerBuffer next;
    if (take_period(state, next, 34))
      check("woken writer period completes", state.complete_period(next.ticket));
  }
  for (uint32_t i = 0; i < period_count; ++i) {
    if (i == 2 && completed)
      continue;
    check("woken writer preserves other leases", matches_period(held[i], 30 + i));
    check("remaining consumer completes after wakeup", state.complete_period(held[i].ticket));
  }
  check_equal("buffered wakeup cleanup is empty", state.snapshot().reserved_frames, 0);
}

sync<void> buffered_stop_preserves_lease() {
  KPRINT("[playback-state] CASE stop cancels buffered writer without retiring consumer lease\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 40, period_count))
    co_return;
  ConsumerBuffer held;
  if (!take_period(state, held, 40))
    co_return;
  fill_period(source, 44);
  auto pending = state.write_period(generation, source);
  check("buffered stop writer actually suspends", !pending.await_ready());
  state.stop();
  check("buffered stop changes phase", state.snapshot().phase == PlaybackState::Phase::STOPPED);
  check_equal("buffered stop retains all capacity", state.snapshot().reserved_frames, 4096);
  ConsumerBuffer unavailable;
  check("stop does not hand out ready audio", !state.try_take_ready(unavailable));
  check("rearm rejects held consumer lease", !state.rearm_after_quiesce());
  check("rejected lease rearm preserves generation", state.snapshot().generation == generation);
  check("rejected lease rearm preserves STOPPED", state.snapshot().phase == PlaybackState::Phase::STOPPED);
  check_equal("rejected lease rearm preserves capacity", state.snapshot().reserved_frames, 4096);
  check("PCM lease survives stop and rejected rearm", matches_period(held, 40));
  check_equal("stop cancels pending buffered writer", co_await pending, Syscall::EPIPE);
  check_equal("stopped buffered stream rejects later writer",
              co_await state.write_period(generation, source), Syscall::EPIPE);
  check("stopped consumer may complete", state.complete_period(held.ticket));
  check_equal("stopped completion releases only its lease", state.snapshot().reserved_frames, 3 * period_frames);
  check("rearm succeeds after consumer completes", state.rearm_after_quiesce());
  check_equal("rearm discards remaining ready capacity", state.snapshot().reserved_frames, 0);
  check("rearmed stopped case has no ready audio", !state.try_take_ready(unavailable));
}

sync<void> buffered_rearm_discards_ready() {
  KPRINT("[playback-state] CASE rearm discards ready audio and rejects old buffered writer\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 50, period_count))
    co_return;
  fill_period(source, 54);
  auto pending = state.write_period(generation, source);
  check("ready-full buffered writer actually suspends", !pending.await_ready());
  state.stop();
  // No consumer owns these periods. Rearm before awaiting the canceled writer.
  check("ready-only stream can rearm", state.rearm_after_quiesce());
  const auto current = state.snapshot();
  check("buffered rearm advances generation once", current.generation == generation + 1);
  check("buffered rearm is ACCEPTING", current.phase == PlaybackState::Phase::ACCEPTING);
  check_equal("buffered rearm resets capacity", current.reserved_frames, 0);
  ConsumerBuffer empty;
  check("buffered rearm discards the entire ready queue", !state.try_take_ready(empty));
  PCMFrame new_source[period_frames];
  fill_period(new_source, 55);
  check_equal("new buffered generation accepts a period",
              co_await state.write_period(current.generation, new_source), period_bytes);
  check_equal("old pending buffered writer returns EPIPE", co_await pending, Syscall::EPIPE);
  check_equal("old buffered waiter cannot consume new capacity", state.snapshot().reserved_frames, period_frames);
  check_equal("old buffered generation rejects with free capacity",
              co_await state.write_period(generation, source), Syscall::EPIPE);
  check_equal("stale buffered writer leaves capacity unchanged", state.snapshot().reserved_frames, period_frames);
  ConsumerBuffer current_buffer;
  if (take_period(state, current_buffer, 55)) {
    check("new consumer ticket uses rearmed generation", current_buffer.ticket.gen == current.generation);
    check("old generation ticket cannot complete new stream",
          !state.complete_period({generation, current_buffer.ticket.seq, current_buffer.ticket.slot}));
    check_equal("old generation ticket preserves new lease", state.snapshot().reserved_frames, period_frames);
    check("new generation buffered completion succeeds", state.complete_period(current_buffer.ticket));
  }
  check_equal("buffered rearm cleanup is empty", state.snapshot().reserved_frames, 0);
  check("new generation queue contains no old audio", !state.try_take_ready(empty));
}

sync<void> buffered_failure_cancels_writer() {
  KPRINT("[playback-state] CASE failure cancels buffered writer and preserves old consumer release\n");
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  PCMFrame source[period_frames];
  if (!co_await queue_periods(state, generation, source, 60, period_count))
    co_return;
  ConsumerBuffer held;
  if (!take_period(state, held, 60))
    co_return;
  fill_period(source, 64);
  auto pending = state.write_period(generation, source);
  check("buffered failure writer actually suspends", !pending.await_ready());
  check("stale buffered failure is rejected", !state.fail(generation + 1));
  check("stale failure leaves buffered writer suspended", !pending.await_ready());
  const bool failed = state.fail(generation);
  check("buffered stream enters failure", failed);
  if (!failed)
    state.stop();
  check("buffered failure phase is FAILED", state.snapshot().phase == PlaybackState::Phase::FAILED);
  check_equal("failure retains buffered capacity", state.snapshot().reserved_frames, 4096);
  check_equal("failure cancels pending buffered writer", co_await pending, Syscall::ENODEV);
  check_equal("failed buffered stream rejects later writer",
              co_await state.write_period(generation, source), Syscall::ENODEV);
  ConsumerBuffer unavailable;
  check("failure does not hand out ready audio", !state.try_take_ready(unavailable));
  check("consumer PCM lease survives failure", matches_period(held, 60));
  check("failed stream cannot rearm with consumer", !state.rearm_after_quiesce());
  check("consumer may complete after failure", state.complete_period(held.ticket));
  check("failed consumer duplicate is rejected", !state.complete_period(held.ticket));
  check_equal("failed completion releases only its lease", state.snapshot().reserved_frames, 3 * period_frames);
  state.stop();
  check("buffered stop preserves FAILED", state.snapshot().phase == PlaybackState::Phase::FAILED);
  check("failed stream cannot rearm after consumer completes", !state.rearm_after_quiesce());
  check("failed buffered generation stays unchanged", state.snapshot().generation == generation);
}
// One fixture is retained until guest shutdown: a resumed coroutine can leave
// its CR3 loaded on a peer even after the caller restores its own context.
class MappedUserMemory {
public:
  static constexpr uint64_t base = 0x400000;
  static constexpr uint64_t guard = base + 2 * FRAME_SIZE;
  static constexpr uint64_t last_page = VMM::VA_END - FRAME_SIZE;
  StrongRef<impl::AddressSpace> address_space = impl::AddressSpace::create();

  MappedUserMemory() {
    for (const uint64_t address : {base, base + FRAME_SIZE, last_page})
      impl::map(VA{address}.vpn(), physMem.alloc(), true, true, true,
                address_space->cr3);
  }

  static char *at(uint64_t address) {
    return reinterpret_cast<char *>(address);
  }
};

class UserCopyContext {
  const uint64_t saved_cr3 = get_cr3();
  impl::TCB *const saved_thread = impl::CCB::current()->current_thread;

public:
  explicit UserCopyContext(const MappedUserMemory &memory) {
    check("user-copy fixture starts without a current TCB", saved_thread == nullptr);
    impl::CCB::current()->current_thread = nullptr;
    set_cr3(memory.address_space->cr3_phys());
  }

  ~UserCopyContext() {
    set_cr3(saved_cr3);
    impl::CCB::current()->current_thread = saved_thread;
  }

  UserCopyContext(const UserCopyContext &) = delete;
  UserCopyContext &operator=(const UserCopyContext &) = delete;
};

void fill_user_frames(char *destination, uint32_t tag, uint32_t frame_count,
                      uint32_t first_index = 0) {
  for (uint32_t i = 0; i < frame_count; ++i) {
    const auto frame = sample(tag, first_index + i);
    memcpy(destination + i * sizeof(PCMFrame), &frame, sizeof(frame));
  }
}

sync<void> user_copy_unaligned_owned(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE mapped unaligned user PCM becomes an owned copy\n");
  UserCopyContext context{memory};
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  char *const source = memory.at(memory.base + 1);
  fill_user_frames(source, 70, 2);
  check_equal("unaligned user write accepts two frames",
              co_await audio_write_from_user(state, generation, source, 8), 8);
  memset(source, 0, 8);
  check_equal("user copy reserves one storage slot", state.snapshot().reserved_frames, period_frames);
  ConsumerBuffer buffer;
  const bool taken = state.try_take_ready(buffer);
  check("mapped user write queues audio", taken);
  if (taken) {
    check("mapped unaligned stereo PCM survives user overwrite", matches_frames(buffer, 70, 2));
    check("user-copy ticket retains generation", buffer.ticket.gen == generation);
    check("user-copy lease completes", state.complete_period(buffer.ticket));
  }
  check_equal("user-copy completion releases storage", state.snapshot().reserved_frames, 0);
  ConsumerBuffer empty;
  check("user copy queues no extra audio", !state.try_take_ready(empty));
}

sync<void> user_copy_guard_faults(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE real user-copy faults publish only complete PCM frames\n");
  UserCopyContext context{memory};
  constexpr unsigned char prefix[] = {0x64, 0x00, 0x9C, 0xFF, 0xC8};
  for (const uint32_t readable : {5, 3, 0}) {
    PlaybackState state;
    const auto generation = state.snapshot().generation;
    char *const source = memory.at(memory.guard - readable);
    for (uint32_t i = 0; i < readable; ++i)
      source[i] = prefix[i];
    const bool has_frame = readable == 5;
    check_equal("guard fault returns complete bytes or EFAULT",
                co_await audio_write_from_user(state, generation, source, 8),
                has_frame ? 4 : Syscall::EFAULT);
    if (readable != 0)
      memset(source, 0, readable);
    check_equal("guard fault allocates only for a complete frame",
                state.snapshot().reserved_frames, has_frame ? period_frames : 0);
    ConsumerBuffer buffer;
    const bool taken = state.try_take_ready(buffer);
    check_equal("guard fault queues only a complete frame", taken, has_frame);
    if (taken) {
      check("guard fault exposes exactly the first complete stereo frame",
            has_frame && buffer.data != nullptr && buffer.frame_count == 1 &&
            buffer.data[0].left == 100 && buffer.data[0].right == -100);
      check("guard-fault consumer completes", state.complete_period(buffer.ticket));
    }
    check_equal("guard-fault cleanup releases storage", state.snapshot().reserved_frames, 0);
    ConsumerBuffer empty;
    check("guard fault never queues a trailing partial frame", !state.try_take_ready(empty));
  }
}

sync<void> user_copy_validation(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE user length and address validation precede acceptance\n");
  UserCopyContext context{memory};
  PCMFrame kernel_source{100, -100};
  struct Request {
    const char *name;
    uint64_t address;
    uint64_t bytes;
    int64_t result;
  };
  const Request requests[] = {
      {"seven user bytes return EINVAL", memory.base + 1, 7, Syscall::EINVAL},
      {"invalid length precedes user fault", memory.guard, 7, Syscall::EINVAL},
      {"invalid length precedes null fault", 0, 7, Syscall::EINVAL},
      {"zero null user request succeeds", 0, 0, 0},
      {"zero invalid user address succeeds", UINT64_MAX, 0, 0},
      {"nonzero null user request returns EFAULT", 0, 4, Syscall::EFAULT},
      {"below user range returns EFAULT", VMM::VA_START.va() - 1, 4, Syscall::EFAULT},
      {"kernel source returns EFAULT", reinterpret_cast<uint64_t>(&kernel_source), 4, Syscall::EFAULT},
      {"upper canonical address returns EFAULT", UINT64_C(0xFFFF800000000000), 4, Syscall::EFAULT},
      {"noncanonical address returns EFAULT", UINT64_C(0x0001000000000000), 4, Syscall::EFAULT},
      {"user range end returns EFAULT", VMM::VA_END, 4, Syscall::EFAULT},
      {"request crossing user range end returns EFAULT", VMM::VA_END - 4, 8, Syscall::EFAULT},
      {"wrapping address returns EFAULT", UINT64_MAX - 3, 8, Syscall::EFAULT},
      {"wrapping length returns EFAULT", memory.base, UINT64_MAX - 3, Syscall::EFAULT},
  };
  fill_user_frames(memory.at(memory.base + 1), 72, 2);
  fill_user_frames(memory.at(VMM::VA_END - 4), 73, 1);
  for (const auto &request : requests) {
    PlaybackState state;
    const auto before = state.snapshot();
    auto write = audio_write_from_user(state, before.generation,
                                       memory.at(request.address), request.bytes);
    const bool immediate = write.await_ready();
    check("invalid or zero user request completes immediately", immediate);
    if (!immediate)
      state.stop();
    check_equal(request.name, co_await write, request.result);
    const auto after = state.snapshot();
    check_equal("rejected or zero user write reserves nothing", after.reserved_frames, 0);
    check("validation preserves phase and generation",
          after.phase == before.phase && after.generation == before.generation);
    ConsumerBuffer unexpected;
    const bool taken = state.try_take_ready(unexpected);
    check("invalid or zero user request queues nothing", !taken);
    if (taken)
      check("unexpected validation audio can be retired", state.complete_period(unexpected.ticket));
  }

  PlaybackState state;
  const auto generation = state.snapshot().generation;
  check_equal("last complete frame in user range is accepted",
              co_await audio_write_from_user(state, generation, memory.at(VMM::VA_END - 4), 4), 4);
  ConsumerBuffer buffer;
  const bool taken = state.try_take_ready(buffer);
  check("range-end frame is ready", taken);
  if (taken) {
    check("range-end PCM is intact", matches_frames(buffer, 73, 1));
    check("range-end frame completes", state.complete_period(buffer.ticket));
  }
  check_equal("range-end completion empties storage", state.snapshot().reserved_frames, 0);
}

sync<void> user_copy_oversized_retry(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE oversized user write returns one period and retries the remainder\n");
  UserCopyContext context{memory};
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  char *const source = memory.at(memory.base);
  fill_user_frames(source, 74, 2 * period_frames);
  const auto first = co_await audio_write_from_user(state, generation, source, 2 * period_bytes);
  check_equal("oversized user write accepts exactly 4096 bytes", first, period_bytes);
  check_equal("oversized user write initially owns one slot", state.snapshot().reserved_frames, period_frames);
  if (first != period_bytes)
    co_return;
  check_equal("user retry accepts the remaining 4096 bytes",
              co_await audio_write_from_user(state, generation, source + first, 2 * period_bytes - first),
              period_bytes);
  check_equal("user retry owns exactly two slots", state.snapshot().reserved_frames, 2 * period_frames);
  memset(source, 0, 2 * period_bytes);
  for (uint32_t i = 0; i < 2; ++i) {
    ConsumerBuffer buffer;
    const bool taken = state.try_take_ready(buffer);
    check("each user retry period is ready in FIFO order", taken);
    if (taken) {
      check("user retry preserves every original PCM frame",
            matches_frames(buffer, 74, period_frames, i * period_frames));
      check("user retry ticket retains generation", buffer.ticket.gen == generation);
      check("user retry consumer completes", state.complete_period(buffer.ticket));
    }
  }
  check_equal("user retry completions empty storage", state.snapshot().reserved_frames, 0);
  ConsumerBuffer empty;
  check("user retry queues no extra period", !state.try_take_ready(empty));
}

sync<bool> queue_user_slots(PlaybackState &state, uint64_t generation,
                            char *source, uint32_t first_tag) {
  for (uint32_t i = 0; i < period_count; ++i) {
    fill_user_frames(source, first_tag + i, 1);
    const auto written = co_await audio_write_from_user(state, generation, source, 4);
    check_equal("mapped user frame fills one slot", written, 4);
    if (written != 4)
      co_return false;
  }
  check_equal("four short user writes fill storage", state.snapshot().reserved_frames, 4096);
  co_return true;
}

sync<void> check_user_zero(PlaybackState &state, uint64_t generation,
                           const char *source) {
  const char *const sources[] = {nullptr, source, MappedUserMemory::at(UINT64_MAX)};
  for (const char *pointer : sources) {
    const auto before = state.snapshot();
    auto zero = audio_write_from_user(state, generation, pointer, 0);
    const bool immediate = zero.await_ready();
    check("zero user write never waits for storage", immediate);
    if (!immediate)
      state.stop();
    check_equal("zero user write ignores pointer and stream state", co_await zero, 0);
    const auto after = state.snapshot();
    check("zero user write preserves phase and generation",
          after.phase == before.phase && after.generation == before.generation);
    check_equal("zero user write preserves storage", after.reserved_frames, before.reserved_frames);
  }
}

sync<void> user_copy_completion_wakes_writer(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE copied user PCM waits for a consumer slot without borrowing user data\n");
  UserCopyContext context{memory};
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  char *const source = memory.at(memory.base + 1);
  if (!co_await queue_user_slots(state, generation, source, 80))
    co_return;
  ConsumerBuffer held[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    const bool taken = state.try_take_ready(held[i]);
    check("short user period can be leased", taken);
    if (!taken)
      co_return;
    check("leased user PCM is intact", matches_frames(held[i], 80 + i, 1));
  }
  co_await check_user_zero(state, generation, source);
  fill_user_frames(source, 84, 1);
  auto pending = audio_write_from_user(state, generation, source, 4);
  check("four user leases actually suspend the copied writer", !pending.await_ready());
  fill_user_frames(source, 85, 1);
  ConsumerBuffer empty;
  check("full user leases queue no fifth period", !state.try_take_ready(empty));
  check("overwriting user memory does not wake the writer", !pending.await_ready());
  const bool completed = state.complete_period(held[2].ticket);
  check("one user consumer releases a slot", completed);
  if (!completed)
    state.stop();
  const auto written = co_await pending;
  check_equal("completion wakes copied user write", written, 4);
  check_equal("copied user writer refills one slot", state.snapshot().reserved_frames, 4096);
  if (written == 4) {
    ConsumerBuffer buffer;
    const bool taken = state.try_take_ready(buffer);
    check("woken user period is ready", taken);
    if (taken) {
      check("blocked user write owns the pre-wait PCM copy", matches_frames(buffer, 84, 1));
      check("woken user lease completes", state.complete_period(buffer.ticket));
    }
  }
  for (uint32_t i = 0; i < period_count; ++i) {
    if (i == 2 && completed)
      continue;
    check("user wakeup preserves other leases", matches_frames(held[i], 80 + i, 1));
    check("remaining user lease completes", state.complete_period(held[i].ticket));
  }
  check_equal("user wakeup cleanup empties storage", state.snapshot().reserved_frames, 0);
  check("user wakeup leaves no extra ready audio", !state.try_take_ready(empty));
}

sync<void> user_copy_stop_and_generation(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE stop cancels a copied user writer across rearm and generation change\n");
  UserCopyContext context{memory};
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  char *const source = memory.at(memory.base + 1);
  if (!co_await queue_user_slots(state, generation, source, 90))
    co_return;
  fill_user_frames(source, 94, 1);
  auto pending = audio_write_from_user(state, generation, source, 4);
  check("ready-full user queue actually suspends copied writer", !pending.await_ready());
  state.stop();
  check("user stop preserves four storage slots", state.snapshot().reserved_frames == 4096);
  co_await check_user_zero(state, generation, source);
  check_equal("stopped stream rejects a valid user write",
              co_await audio_write_from_user(state, generation, source, 4), Syscall::EPIPE);
  ConsumerBuffer empty;
  check("stopped user queue hands out no audio", !state.try_take_ready(empty));
  const bool rearmed = state.rearm_after_quiesce();
  check("ready-only user queue rearms", rearmed);
  if (!rearmed) {
    check_equal("stop still settles copied user writer", co_await pending, Syscall::EPIPE);
    co_return;
  }
  const auto current = state.snapshot();
  check("user rearm advances generation", current.generation == generation + 1);
  check_equal("user rearm discards all old audio storage", current.reserved_frames, 0);
  fill_user_frames(source, 95, 1);
  check_equal("new user generation accepts PCM",
              co_await audio_write_from_user(state, current.generation, source, 4), 4);
  check_equal("stop cancels old copied user writer with EPIPE", co_await pending, Syscall::EPIPE);
  check_equal("old copied user waiter cannot consume new storage", state.snapshot().reserved_frames, period_frames);
  check_equal("stale user generation rejects with EPIPE",
              co_await audio_write_from_user(state, generation, source, 4), Syscall::EPIPE);
  co_await check_user_zero(state, generation, source);
  memset(source, 0, 4);
  ConsumerBuffer buffer;
  const bool taken = state.try_take_ready(buffer);
  check("new user generation has ready PCM", taken);
  if (taken) {
    check("new user generation contains no canceled PCM", matches_frames(buffer, 95, 1));
    check("new user consumer ticket has current generation", buffer.ticket.gen == current.generation);
    check("new user generation completes", state.complete_period(buffer.ticket));
  }
  check_equal("user generation cleanup empties storage", state.snapshot().reserved_frames, 0);
  check("user generation queues no old or zero-length audio", !state.try_take_ready(empty));
}

sync<void> user_copy_failure(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE failure cancels a copied user writer but zero bytes still succeed\n");
  UserCopyContext context{memory};
  PlaybackState state;
  const auto generation = state.snapshot().generation;
  char *const source = memory.at(memory.base + 1);
  if (!co_await queue_user_slots(state, generation, source, 100))
    co_return;
  fill_user_frames(source, 104, 1);
  auto pending = audio_write_from_user(state, generation, source, 4);
  check("failure case actually suspends user writer", !pending.await_ready());
  const bool failed = state.fail(generation);
  check("user stream enters failure", failed);
  if (!failed)
    state.stop();
  check_equal("failure settles copied user writer", co_await pending, Syscall::ENODEV);
  co_await check_user_zero(state, generation, source);
  check_equal("failed stream rejects valid user PCM",
              co_await audio_write_from_user(state, generation, source, 4), Syscall::ENODEV);
  check_equal("failed user queue preserves old storage", state.snapshot().reserved_frames, 4096);
  ConsumerBuffer unavailable;
  check("failed user queue hands out no audio", !state.try_take_ready(unavailable));
}
sync<void> audio_file_contract(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE AudioFile virtual metadata, errors, and mapped user PCM\n");
  UserCopyContext context{memory};
  StrongRef<PlaybackState> playback{new PlaybackState};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  const auto before = audio->snapshot();
  check("audio OpenFile has AUDIO type", file->type == impl::AUDIO);
  check("audio OpenFile is write-only", !file->rd && file->wr);
  check("audio OpenFile is not seeking", file->seeking() == nullptr);
  check("audio snapshot forwards accepting phase", before.phase == PlaybackState::Phase::ACCEPTING);
  check_equal("audio snapshot forwards capacity", before.capacity_frames, 4096);
  check("audio virtual read returns encoded EBADF",
        co_await file->read(nullptr, 4) == static_cast<uint64_t>(Syscall::EBADF));
  check("zero-length audio read still returns encoded EBADF",
        co_await file->read(nullptr, 0) == static_cast<uint64_t>(Syscall::EBADF));
  for (char *source : {static_cast<char *>(nullptr), memory.at(UINT64_MAX)}) {
    auto zero = file->write(source, 0);
    check("zero audio file write completes immediately", zero.await_ready());
    check_equal("zero audio file write returns zero", co_await zero, 0);
  }
  PCMFrame kernel_source{100, -100};
  struct Request {
    const char *name;
    char *source;
    uint64_t bytes;
    int64_t result;
  };
  const Request requests[] = {
      {"audio file propagates EINVAL", memory.at(memory.base + 1), 7, Syscall::EINVAL},
      {"audio file validates length before user fault", memory.at(memory.guard), 7, Syscall::EINVAL},
      {"audio file rejects null user data", nullptr, 4, Syscall::EFAULT},
      {"audio file propagates unmapped user EFAULT", memory.at(memory.guard), 4, Syscall::EFAULT},
      {"audio file rejects a kernel bounce buffer", reinterpret_cast<char *>(&kernel_source), 4, Syscall::EFAULT},
  };
  for (const auto &request : requests) {
    check(request.name, co_await file->write(request.source, request.bytes) ==
                            static_cast<uint64_t>(request.result));
    check_equal("rejected audio file write reserves nothing", audio->snapshot().reserved_frames, 0);
  }
  const auto after = audio->snapshot();
  check("audio zero and error calls preserve phase and generation",
        after.phase == before.phase && after.generation == before.generation);
  ConsumerBuffer empty;
  check("audio zero and error calls queue nothing", !playback->try_take_ready(empty));
  char *const source = memory.at(memory.base + 1);
  fill_user_frames(source, 110, 2);
  check_equal("audio virtual write accepts unaligned user PCM", co_await file->write(source, 8), 8);
  memset(source, 0, 8);
  check_equal("audio virtual write reserves one slot", audio->snapshot().reserved_frames, period_frames);
  ConsumerBuffer buffer;
  const bool taken = playback->try_take_ready(buffer);
  check("audio virtual write publishes PCM", taken);
  if (taken) {
    check("audio virtual PCM survives user overwrite", matches_frames(buffer, 110, 2));
    check("audio virtual ticket has current generation", buffer.ticket.gen == before.generation);
    check("audio virtual consumer completes", playback->complete_period(buffer.ticket));
  }
  check_equal("audio virtual completion empties storage", audio->snapshot().reserved_frames, 0);
  check("audio virtual copy queues no extra PCM", !playback->try_take_ready(empty));
}

sync<void> audio_file_oversized_retry(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE AudioFile virtual write returns a partial period and supports retry\n");
  UserCopyContext context{memory};
  StrongRef<PlaybackState> playback{new PlaybackState};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  char *const source = memory.at(memory.base);
  fill_user_frames(source, 111, 2 * period_frames);
  const auto first = co_await file->write(source, 2 * period_bytes);
  check_equal("oversized audio file write returns 4096 bytes", first, period_bytes);
  check_equal("oversized audio file write uses one slot", audio->snapshot().reserved_frames, period_frames);
  if (first != period_bytes)
    co_return;
  check_equal("audio file retry accepts remaining period",
              co_await file->write(source + first, 2 * period_bytes - first), period_bytes);
  check_equal("audio file retry uses exactly two slots", audio->snapshot().reserved_frames, 2 * period_frames);
  memset(source, 0, 2 * period_bytes);
  for (uint32_t i = 0; i < 2; ++i) {
    ConsumerBuffer buffer;
    const bool taken = playback->try_take_ready(buffer);
    check("audio file retry periods arrive in FIFO order", taken);
    if (taken) {
      check("audio file retry preserves all original PCM",
            matches_frames(buffer, 111, period_frames, i * period_frames));
      check("audio file retry consumer completes", playback->complete_period(buffer.ticket));
    }
  }
  check_equal("audio file retry cleanup empties storage", audio->snapshot().reserved_frames, 0);
  ConsumerBuffer empty;
  check("audio file retry queues no extra period", !playback->try_take_ready(empty));
}

sync<void> audio_file_guard_faults(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE AudioFile virtual user faults retain only complete frames\n");
  UserCopyContext context{memory};
  constexpr unsigned char prefix[] = {0x64, 0x00, 0x9C, 0xFF, 0xC8};
  for (const uint32_t readable : {5, 3, 0}) {
    StrongRef<PlaybackState> playback{new PlaybackState};
    auto *const audio = new impl::AudioFile(playback);
    StrongRef<impl::OpenFile> file{audio};
    char *const source = memory.at(memory.guard - readable);
    for (uint32_t i = 0; i < readable; ++i)
      source[i] = prefix[i];
    const bool has_frame = readable == 5;
    check("audio file fault returns complete bytes or encoded EFAULT",
          co_await file->write(source, 8) ==
              static_cast<uint64_t>(has_frame ? 4 : Syscall::EFAULT));
    if (readable != 0)
      memset(source, 0, readable);
    check_equal("audio file fault allocates only for a complete frame",
                audio->snapshot().reserved_frames, has_frame ? period_frames : 0);
    ConsumerBuffer buffer;
    const bool taken = playback->try_take_ready(buffer);
    check_equal("audio file fault queues only a complete frame", taken, has_frame);
    if (taken) {
      check("audio file fault exposes only the valid stereo prefix",
            has_frame && buffer.data != nullptr && buffer.frame_count == 1 &&
                buffer.data[0].left == 100 && buffer.data[0].right == -100);
      check("audio file fault consumer completes", playback->complete_period(buffer.ticket));
    }
    check_equal("audio file fault cleanup empties storage", audio->snapshot().reserved_frames, 0);
    ConsumerBuffer empty;
    check("audio file fault queues no partial frame", !playback->try_take_ready(empty));
  }
}

sync<bool> queue_audio_file_slots(const StrongRef<impl::OpenFile> &file,
                                   char *source, uint32_t first_tag) {
  for (uint32_t i = 0; i < period_count; ++i) {
    fill_user_frames(source, first_tag + i, 1);
    const auto written = co_await file->write(source, 4);
    check_equal("virtual audio file write fills one slot", written, 4);
    if (written != 4)
      co_return false;
  }
  co_return true;
}

sync<void> audio_file_serializes_writers(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE AudioFile serializes a faulting writer behind a blocked writer\n");
  UserCopyContext context{memory};
  StrongRef<PlaybackState> playback{new PlaybackState};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  char *const source = memory.at(memory.base + 1);
  if (!co_await queue_audio_file_slots(file, source, 120))
    co_return;
  fill_user_frames(source, 124, 1);
  auto active = file->write(source, 4);
  check("full storage suspends active file writer", !active.await_ready());
  auto faulting = file->write(memory.at(memory.guard), 4);
  // A faulting request would finish immediately if it bypassed the writer lock.
  check("faulting file writer waits behind active writer", !faulting.await_ready());
  const auto full = audio->snapshot();
  check_equal("file snapshot remains available while writer is blocked", full.reserved_frames, 4096);
  check("file rearm does not wait behind writer lock", !audio->rearm_after_quiesce());
  for (char *zero_source : {static_cast<char *>(nullptr), memory.at(UINT64_MAX)}) {
    auto zero = file->write(zero_source, 0);
    const bool immediate = zero.await_ready();
    check("zero file write bypasses held writer lock", immediate);
    if (!immediate)
      audio->stop();
    check_equal("zero file write succeeds while lock is held", co_await zero, 0);
  }
  check("zero file writes leave active writer blocked", !active.await_ready());
  check("zero file writes leave faulting writer queued", !faulting.await_ready());
  check_equal("zero file writes allocate no extra storage", audio->snapshot().reserved_frames, 4096);
  audio->stop();
  const auto stopped = audio->snapshot();
  check("file stop bypasses held writer lock", stopped.phase == PlaybackState::Phase::STOPPED);
  check("file stop retains generation", stopped.generation == full.generation);
  check("stop settles active file writer with encoded EPIPE",
        co_await active == static_cast<uint64_t>(Syscall::EPIPE));
  check("serialized faulting file writer eventually returns encoded EFAULT",
        co_await faulting == static_cast<uint64_t>(Syscall::EFAULT));
  check_equal("canceled file writers add no storage", audio->snapshot().reserved_frames, 4096);
  check("file control can rearm after both writers settle", audio->rearm_after_quiesce());
  check_equal("file rearm discards old ready storage", audio->snapshot().reserved_frames, 0);
  ConsumerBuffer empty;
  check("canceled and faulting file writers publish no audio", !playback->try_take_ready(empty));
}

sync<void> audio_file_completion_handoff(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE consumer completion hands off two serialized AudioFile writes\n");
  UserCopyContext context{memory};
  StrongRef<PlaybackState> playback{new PlaybackState};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  char *const source = memory.at(memory.base + 1);
  char *const queued_source = memory.at(memory.base + 17);
  if (!co_await queue_audio_file_slots(file, source, 130))
    co_return;
  ConsumerBuffer held[period_count];
  for (uint32_t i = 0; i < period_count; ++i) {
    const bool taken = playback->try_take_ready(held[i]);
    check("file PCM can be leased before handoff", taken);
    if (!taken)
      co_return;
    check("file PCM lease has original samples", matches_frames(held[i], 130 + i, 1));
  }
  fill_user_frames(source, 134, 1);
  fill_user_frames(queued_source, 135, 1);
  auto active = file->write(source, 4);
  auto queued = file->write(queued_source, 4);
  check("consumer leases block active file writer", !active.await_ready());
  check("held writer lock blocks second valid file writer", !queued.await_ready());
  memset(source, 0, 4);
  ConsumerBuffer empty;
  check("blocked file writers publish no early PCM", !playback->try_take_ready(empty));
  const bool completed = playback->complete_period(held[2].ticket);
  check("one file consumer completion releases a slot", completed);
  if (!completed)
    audio->stop();
  check_equal("first completion wakes active file writer", co_await active, 4);
  check("second file writer still waits for capacity", !queued.await_ready());
  ConsumerBuffer first;
  const bool first_taken = playback->try_take_ready(first);
  check("active file writer publishes after completion", first_taken);
  if (first_taken) {
    check("active file writer owns pre-wait user PCM", matches_frames(first, 134, 1));
    const bool retired = playback->complete_period(first.ticket);
    check("active file PCM completion releases next slot", retired);
    if (!retired)
      audio->stop();
  } else {
    audio->stop();
  }
  check_equal("next completion wakes queued file writer", co_await queued, 4);
  memset(queued_source, 0, 4);
  ConsumerBuffer second;
  const bool second_taken = playback->try_take_ready(second);
  check("queued file writer publishes its own PCM", second_taken);
  if (second_taken) {
    check("queued file PCM has correct samples", matches_frames(second, 135, 1));
    check("queued file PCM completes", playback->complete_period(second.ticket));
  }
  for (uint32_t i = 0; i < period_count; ++i) {
    if (i == 2 && completed)
      continue;
    check("file handoff preserves other consumer leases", matches_frames(held[i], 130 + i, 1));
    check("other file consumer lease completes", playback->complete_period(held[i].ticket));
  }
  check_equal("file handoff cleanup empties storage", audio->snapshot().reserved_frames, 0);
  check("file handoff leaves no extra PCM", !playback->try_take_ready(empty));
}

sync<void> audio_file_stop_rearm_generation(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE queued AudioFile writer retains its pre-lock generation across rearm\n");
  UserCopyContext context{memory};
  StrongRef<PlaybackState> playback{new PlaybackState};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  char *const source = memory.at(memory.base + 1);
  char *const queued_source = memory.at(memory.base + 17);
  if (!co_await queue_audio_file_slots(file, source, 140))
    co_return;
  const auto before = audio->snapshot();
  fill_user_frames(source, 144, 1);
  fill_user_frames(queued_source, 145, 1);
  auto active = file->write(source, 4);
  auto queued = file->write(queued_source, 4);
  check("old-generation active file writer is blocked", !active.await_ready());
  check("old-generation second file writer is queued", !queued.await_ready());
  audio->stop();
  check("file stop reaches playback while writers are pending",
        audio->snapshot().phase == PlaybackState::Phase::STOPPED);
  const bool rearmed = audio->rearm_after_quiesce();
  check("file rearm bypasses pending writers with ready-only storage", rearmed);
  check("stop/rearm cancels active file writer with encoded EPIPE",
        co_await active == static_cast<uint64_t>(Syscall::EPIPE));
  check("stop/rearm cancels queued file writer with encoded EPIPE",
        co_await queued == static_cast<uint64_t>(Syscall::EPIPE));
  if (!rearmed)
    co_return;
  const auto current = audio->snapshot();
  check("file rearm advances generation once", current.generation == before.generation + 1);
  check_equal("old queued file writers cannot reserve new-generation storage", current.reserved_frames, 0);
  ConsumerBuffer empty;
  check("old queued file writers cannot publish new-generation PCM", !playback->try_take_ready(empty));
  fill_user_frames(source, 146, 1);
  check_equal("new-generation virtual file write succeeds", co_await file->write(source, 4), 4);
  memset(source, 0, 4);
  ConsumerBuffer buffer;
  const bool taken = playback->try_take_ready(buffer);
  check("new-generation file PCM is ready", taken);
  if (taken) {
    check("new-generation file PCM contains no canceled samples", matches_frames(buffer, 146, 1));
    check("new-generation file ticket is current", buffer.ticket.gen == current.generation);
    check("new-generation file consumer completes", playback->complete_period(buffer.ticket));
  }
  check_equal("file generation cleanup empties storage", audio->snapshot().reserved_frames, 0);
  check("file generation cleanup leaves no old PCM", !playback->try_take_ready(empty));
}

sync<void> audio_file_failure(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE playback failure settles active and queued AudioFile writers\n");
  UserCopyContext context{memory};
  StrongRef<PlaybackState> playback{new PlaybackState};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  char *const source = memory.at(memory.base + 1);
  if (!co_await queue_audio_file_slots(file, source, 150))
    co_return;
  fill_user_frames(source, 154, 1);
  auto active = file->write(source, 4);
  auto queued = file->write(source, 4);
  check("failure case blocks active file writer", !active.await_ready());
  check("failure case queues second file writer", !queued.await_ready());
  const bool failed = playback->fail(audio->snapshot().generation);
  check("file controller can fail playback", failed);
  if (!failed)
    audio->stop();
  check("failure propagates encoded ENODEV to active file writer",
        co_await active == static_cast<uint64_t>(Syscall::ENODEV));
  check("failure propagates encoded ENODEV to queued file writer",
        co_await queued == static_cast<uint64_t>(Syscall::ENODEV));
  check("later file write propagates encoded ENODEV",
        co_await file->write(source, 4) == static_cast<uint64_t>(Syscall::ENODEV));
  check_equal("failed file still accepts a zero-byte write", co_await file->write(nullptr, 0), 0);
  audio->stop();
  check("file stop preserves failure", audio->snapshot().phase == PlaybackState::Phase::FAILED);
  check("failed file cannot rearm", !audio->rearm_after_quiesce());
  check_equal("file failure retains old storage only", audio->snapshot().reserved_frames, 4096);
  ConsumerBuffer empty;
  check("failed file hands out no PCM", !playback->try_take_ready(empty));
}

sync<void> audio_file_owns_playback() {
  KPRINT("[playback-state] CASE AudioFile retains PlaybackState through a single base owner\n");
  StrongRef<PlaybackState> playback{new PlaybackState};
  WeakRef<PlaybackState> weak{playback};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  playback = nullptr;
  StrongRef<PlaybackState> promoted{weak};
  check("audio file retains playback after controller drops its reference", promoted != nullptr);
  check_equal("retained audio file still handles zero writes", co_await file->write(nullptr, 0), 0);
  audio->stop();
  check("retained audio file still forwards stop", audio->snapshot().phase == PlaybackState::Phase::STOPPED);
  promoted = nullptr;
  file = nullptr;
  StrongRef<PlaybackState> expired{weak};
  check("playback expires after its final file owner is dropped", expired == nullptr);
}
struct DescriptorCounters {
  unsigned closed = 0;
  unsigned destroyed = 0;
  unsigned closed_at_destruction = 0;
};

class DescriptorProbe : public impl::OpenFile {
  DescriptorCounters &counters;

public:
  sync<void> close_cleanup() override {
    ++counters.closed;
    co_return;
  }

  explicit DescriptorProbe(DescriptorCounters &counters)
      : OpenFile(impl::AUDIO, false, true), counters(counters) {}

  sync<uint64_t> read(char *, uint64_t) override {
    co_return static_cast<uint64_t>(Syscall::EBADF);
  }

  sync<uint64_t> write(char *, uint64_t) override {
    co_return static_cast<uint64_t>(Syscall::EBADF);
  }

  ~DescriptorProbe() override {
    ++counters.destroyed;
    counters.closed_at_destruction = counters.closed;
  }
};

// Dropping a final descriptor outside close() runs close_cleanup
// asynchronously; let the event loop run it before checking.
sync<void> settle_closes() {
  for (int i = 0; i < 8; ++i) co_await yield();
}

sync<void> descriptor_raii_ownership() {
  KPRINT("[playback-state] CASE descriptor copy assignment and retained references\n");
  DescriptorCounters a, b;
  StrongRef<impl::OpenFile> first{new DescriptorProbe(a)};
  StrongRef<impl::OpenFile> second{new DescriptorProbe(b)};
  {
    impl::FileDescriptor owner{first, false};
    impl::FileDescriptor copy{owner};
    impl::FileDescriptor assigned{second, true};
    assigned = owner;
    co_await settle_closes();
    check_equal("assignment closes displaced final descriptor", b.closed, 1);
    check_equal("displaced object remains strongly owned", b.destroyed, 0);
    owner = owner;
    copy = assigned;
    check_equal("self and same-file assignment do not close source", a.closed, 0);
    owner = impl::FileDescriptor{};
    copy = impl::FileDescriptor{};
    check_equal("remaining assigned descriptor keeps source open", a.closed, 0);
  }
  co_await settle_closes();
  check_equal("RAII last owner invokes hook exactly once", a.closed, 1);
  check_equal("hook precedes retained object destruction", a.destroyed, 0);
  first = nullptr;
  second = nullptr;
  check_equal("first object destroyed once", a.destroyed, 1);
  check_equal("first destructor observes completed hook", a.closed_at_destruction, 1);
  check_equal("second object destroyed once", b.destroyed, 1);
  check_equal("second destructor observes completed hook", b.closed_at_destruction, 1);
  co_return;
}

sync<void> descriptor_table_lifecycle() {
  KPRINT("[playback-state] CASE descriptor table dup resize fork exec and close\n");
  DescriptorCounters a, b;
  StrongRef<impl::OpenFile> first{new DescriptorProbe(a)};
  StrongRef<impl::OpenFile> second{new DescriptorProbe(b)};
  impl::FileDescriptorTable parent;
  const auto fd = parent.open(first, true);
  check_equal("table installs first descriptor", fd, 0);
  auto retained = parent.get(fd);
  first = nullptr;
  check_equal("dup to high descriptor resizes table", parent.dup(fd, 31, false), 31);
  check_equal("resize preserves descriptor ownership", a.closed, 0);
  check("resize preserves get identity", parent.get(31).operator->() == retained.operator->());
  check_equal("same-fd dup preserves sole source", parent.dup(fd, fd, true), fd);
  check_equal("same-file target replacement succeeds", parent.dup(fd, 31, false), 31);
  check_equal("same-file replacements do not invoke hook", a.closed, 0);
  const auto displaced = parent.open(second, false);
  check_equal("different-file target replacement succeeds", parent.dup(fd, displaced, false), displaced);
  co_await settle_closes();
  check_equal("replacement closes displaced last descriptor", b.closed, 1);
  check_equal("replacement retains external object owner", b.destroyed, 0);
  impl::FileDescriptorTable child;
  child.copy_from(parent);
  parent.exec_triggered();
  check("exec removes flagged parent descriptor", parent.get(fd) == nullptr);
  check("exec retains unflagged duplicate", parent.get(31) != nullptr);
  check_equal("nonfinal exec leaves shared file open", a.closed, 0);
  parent.destroy();
  parent.destroy();
  check_equal("fresh fork child keeps file open after parent destroy", a.closed, 0);
  check("fork preserves flagged descriptor", child.get(fd) != nullptr);
  child.exec_triggered();
  check("fork preserves close-on-exec flag", child.get(fd) == nullptr);
  check("fork retains unflagged duplicate", child.get(31) != nullptr);
  check("close first child duplicate", co_await child.close(31));
  check_equal("nonfinal child close leaves file open", a.closed, 0);
  check("close final child duplicate", co_await child.close(displaced));
  check_equal("final child close invokes hook once", a.closed, 1);
  check("closed descriptor no longer resolves", child.get(displaced) == nullptr);
  check("repeated close fails", !co_await child.close(displaced));
  check_equal("retained get reference outlives final close", a.destroyed, 0);
  child.destroy();
  retained = nullptr;
  second = nullptr;
  co_await settle_closes();
  check_equal("retained object eventually destroyed", a.destroyed, 1);
  check_equal("table hook completed before destruction", a.closed_at_destruction, 1);
  check_equal("displaced object eventually destroyed", b.destroyed, 1);
  co_return;
}

sync<void> descriptor_table_teardown_and_limits() {
  KPRINT("[playback-state] CASE descriptor table destructor final exec and failed install\n");
  DescriptorCounters teardown, flagged, rejected;
  StrongRef<impl::OpenFile> file{new DescriptorProbe(teardown)};
  StrongRef<impl::OpenFile> exec_file{new DescriptorProbe(flagged)};
  StrongRef<impl::OpenFile> candidate{new DescriptorProbe(rejected)};
  {
    impl::FileDescriptorTable table;
    const auto fd = table.open(file, false);
    check_equal("destructor fixture duplicates owner", table.dup(fd, 9, false), 9);
    table.open(exec_file, true);
    table.exec_triggered();
    co_await settle_closes();
    check_equal("final flagged exec invokes hook", flagged.closed, 1);
    check_equal("exec does not close unflagged owners", teardown.closed, 0);
  }
  co_await settle_closes();
  check_equal("table destructor releases duplicated owners once", teardown.closed, 1);
  check_equal("table destructor leaves external reference alive", teardown.destroyed, 0);
  {
    impl::FileDescriptorTable full;
    // Use a fresh object: a terminal file must never be installed again.
    DescriptorCounters filler_counts;
    StrongRef<impl::OpenFile> filler{new DescriptorProbe(filler_counts)};
    for (uint64_t i = 0; i < impl::FileDescriptorTable::MAX_FDS; ++i)
      check_equal("fill table in descriptor order", full.open(filler, false), i);
    check_equal("full table rejects install", full.open(candidate, false), Syscall::EMFILE);
    check_equal("failed install does not close candidate", rejected.closed, 0);
    full.destroy();
    co_await settle_closes();
    check_equal("destroy releases all filler owners exactly once", filler_counts.closed, 1);
    filler = nullptr;
    check_equal("filler destroyed after close", filler_counts.closed_at_destruction, 1);
    // full is now empty before filler_counts leaves scope.
  }
  {
    impl::FileDescriptorTable retry;
    const auto fd = retry.open(candidate, false);
    check_equal("failed install leaves candidate installable", fd, 0);
    check("candidate closes normally after retry", co_await retry.close(fd));
  }
  check_equal("candidate hook runs only after successful install", rejected.closed, 1);
  co_return;
}

sync<void> audio_file_last_descriptor_close(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE final descriptor close cancels retained audio writers permanently\n");
  UserCopyContext context{memory};
  StrongRef<PlaybackState> playback{new PlaybackState};
  auto *const audio = new impl::AudioFile(playback);
  StrongRef<impl::OpenFile> file{audio};
  impl::FileDescriptorTable table;
  const auto fd = table.open(file, true);
  check_equal("audio duplicate installs unflagged owner", table.dup(fd, 12, false), 12);
  auto retained = table.get(fd);
  file = nullptr;
  char *const source = memory.at(memory.base + 1);
  if (!co_await queue_audio_file_slots(retained, source, 180))
    co_return;
  ConsumerBuffer held;
  const bool taken = playback->try_take_ready(held);
  check("consumer takes lease before final close", taken);
  auto active = retained->write(source, 4);
  auto queued = retained->write(memory.at(memory.guard), 4);
  check("capacity-blocked retained writer suspends", !active.await_ready());
  check("invalid-pointer writer queues behind active writer", !queued.await_ready());
  const auto before = audio->snapshot();
  table.exec_triggered();
  check("nonfinal exec removes flagged audio descriptor", table.get(fd) == nullptr);
  check("unflagged audio duplicate survives exec", table.get(12) != nullptr);
  check("nonfinal descriptor close leaves audio accepting", audio->snapshot().phase == PlaybackState::Phase::ACCEPTING);
  check("nonfinal close leaves active writer suspended", !active.await_ready());
  check("nonfinal close leaves queued writer suspended", !queued.await_ready());
  check("final audio descriptor closes", co_await table.close(12));
  const bool stopped = audio->snapshot().phase == PlaybackState::Phase::STOPPED;
  check("final close stops playback with retained get reference", stopped);
  check_equal("final close does not change generation", audio->snapshot().generation, before.generation);
  // Recover after a failed state check, but never mask a missing close wakeup.
  if (!stopped)
    audio->stop();
  check_equal("final close cancels capacity-blocked writer", co_await active, Syscall::EPIPE);
  check_equal("queued writer checks terminal close before invalid user copy", co_await queued, Syscall::EPIPE);
  check("closed audio refuses rearm with consumer lease", !audio->rearm_after_quiesce());
  if (taken) {
    check("consumer PCM survives final close", matches_frames(held, 180, 1));
    check("consumer can complete after final close", playback->complete_period(held.ticket));
  }
  check("closed audio refuses rearm after consumer completion", !audio->rearm_after_quiesce());
  check_equal("closed audio rejects valid future write", co_await retained->write(source, 4), Syscall::EPIPE);
  check_equal("closed audio rejects invalid future write before copy", co_await retained->write(memory.at(memory.guard), 4), Syscall::EPIPE);
  check_equal("closed audio still accepts zero write", co_await retained->write(memory.at(UINT64_MAX), 0), 0);
  ConsumerBuffer unavailable;
  check("closed playback hands out no further buffers", !playback->try_take_ready(unavailable));
  check("repeated final close fails", !co_await table.close(12));
  table.destroy();
  check("table cleanup cannot rearm terminal audio", !audio->rearm_after_quiesce());
}

sync<void> audio_controller_exclusive_ownership() {
  KPRINT("[playback-state] CASE audio controller exclusivity across dup fork exec and retained references\n");
  impl::AudioOpenController controller;
  impl::FileDescriptorTable parent, child, contender;
  const auto fd = controller.open(parent, true);
  check_equal("controller first open installs descriptor", fd, 0);
  if (fd < 0)
    co_return;
  auto retained = parent.get(fd);
  check("controller installs writable audio file", retained != nullptr && retained->type == impl::AUDIO && retained->wr && !retained->rd);
  if (retained == nullptr)
    co_return;
  auto *audio = static_cast<impl::AudioFile *>(retained.operator->());
  WeakRef<impl::OpenFile> old_file{retained};
  check_equal("independent open in another table is busy", controller.open(contender, false), Syscall::EBUSY);
  check_equal("duplicate shares controller reservation", parent.dup(fd, 7, false), 7);
  child.copy_from(parent);
  parent.exec_triggered();
  check("controller open forwards close-on-exec flag", parent.get(fd) == nullptr);
  check("unflagged controller duplicate survives exec", parent.get(7) != nullptr);
  check("nonfinal controller exec leaves stream accepting", audio->snapshot().phase == PlaybackState::Phase::ACCEPTING);
  parent.destroy();
  check_equal("fork child keeps controller busy", controller.open(contender, false), Syscall::EBUSY);
  child.destroy();
  co_await settle_closes();
  check("last controller descriptor stops retained file", audio->snapshot().phase == PlaybackState::Phase::STOPPED);
  check_equal("retained file keeps controller busy after final close", controller.open(contender, false), Syscall::EBUSY);
  retained = nullptr;
  {
    StrongRef<impl::OpenFile> expired{old_file};
    check("controller does not keep old file alive", expired == nullptr);
  }
  const auto fresh_fd = controller.open(contender, false);
  check_equal("dropping last file reference permits fresh open", fresh_fd, 0);
  if (fresh_fd >= 0) {
    auto fresh = contender.get(fresh_fd);
    if (fresh != nullptr) {
      auto *fresh_audio = static_cast<impl::AudioFile *>(fresh.operator->());
      const auto state = fresh_audio->snapshot();
      check("reopened stream is accepting", state.phase == PlaybackState::Phase::ACCEPTING);
      check_equal("reopened stream has fresh generation", state.generation, 1);
      check_equal("reopened stream has empty storage", state.reserved_frames, 0);
    } else {
      check("fresh descriptor resolves", false);
    }
    fresh = nullptr;
    check("fresh descriptor closes", co_await contender.close(fresh_fd));
  }
  const auto again = controller.open(contender, true);
  check_equal("second retirement also releases gate", again, 0);
  contender.exec_triggered();
  check("repeated open forwards close-on-exec", contender.get(0) == nullptr);
  co_return;
}

sync<void> audio_controller_install_rollback_and_teardown() {
  KPRINT("[playback-state] CASE controller failed install rollback and gate outlives controller\n");
  impl::AudioOpenController controller;
  DescriptorCounters counts;
  StrongRef<impl::OpenFile> filler{new DescriptorProbe(counts)};
  impl::FileDescriptorTable full, available;
  for (uint64_t i = 0; i < impl::FileDescriptorTable::MAX_FDS; ++i)
    check_equal("controller rollback fixture fills table", full.open(filler, false), i);
  check_equal("controller propagates failed FD installation", controller.open(full, false), Syscall::EMFILE);
  check_equal("repeated failed installation releases reservation", controller.open(full, true), Syscall::EMFILE);
  const auto fd = controller.open(available, false);
  check_equal("failed installations do not leave controller busy", fd, 0);
  if (fd >= 0)
    check("rollback recovery descriptor closes", co_await available.close(fd));
  full.destroy();
  co_await settle_closes();
  check_equal("rollback fixture releases filler once", counts.closed, 1);

  impl::FileDescriptorTable surviving_table;
  StrongRef<impl::OpenFile> surviving_file;
  {
    impl::AudioOpenController short_lived;
    const auto survivor = short_lived.open(surviving_table, false);
    check_equal("short-lived controller opens file", survivor, 0);
    if (survivor >= 0)
      surviving_file = surviving_table.get(survivor);
  }
  check("file survives controller destruction", surviving_file != nullptr);
  surviving_table.destroy();
  co_await settle_closes();
  if (surviving_file != nullptr) {
    auto *audio = static_cast<impl::AudioFile *>(surviving_file.operator->());
    check("orphaned controller file still cancels on close", audio->snapshot().phase == PlaybackState::Phase::STOPPED);
    WeakRef<impl::OpenFile> weak{surviving_file};
    surviving_file = nullptr;
    StrongRef<impl::OpenFile> expired{weak};
    check("file cleanup safely completes after controller destruction", expired == nullptr);
  }
  co_return;
}

sync<void> audio_controller_blocked_writers(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE controller stays busy until canceled writers and retained owner retire\n");
  UserCopyContext context{memory};
  impl::AudioOpenController controller;
  impl::FileDescriptorTable table, contender;
  const auto fd = controller.open(table, false);
  check_equal("controller writer fixture opens", fd, 0);
  if (fd < 0)
    co_return;
  auto retained = table.get(fd);
  if (retained == nullptr) {
    check("controller writer descriptor resolves", false);
    co_return;
  }
  auto *audio = static_cast<impl::AudioFile *>(retained.operator->());
  char *const source = memory.at(memory.base + 1);
  if (!co_await queue_audio_file_slots(retained, source, 190))
    co_return;
  auto active = retained->write(source, 4);
  auto queued = retained->write(memory.at(memory.guard), 4);
  check("controller active writer waits for capacity", !active.await_ready());
  check("controller invalid-pointer writer waits for serialization", !queued.await_ready());
  check("controller final descriptor closes during writes", co_await table.close(fd));
  const bool stopped = audio->snapshot().phase == PlaybackState::Phase::STOPPED;
  check("controller final close stops before destruction", stopped);
  if (!stopped)
    audio->stop();
  check_equal("controller cannot reopen while canceled writers retain owner", controller.open(contender, false), Syscall::EBUSY);
  check_equal("controller active writer cancels", co_await active, Syscall::EPIPE);
  check_equal("controller queued writer cancels before user copy", co_await queued, Syscall::EPIPE);
  check_equal("settled writes alone do not drop retained owner", controller.open(contender, false), Syscall::EBUSY);
  retained = nullptr;
  const auto fresh_fd = controller.open(contender, false);
  check_equal("controller reopens after canceled operation owner retires", fresh_fd, 0);
  if (fresh_fd >= 0) {
    auto fresh = contender.get(fresh_fd);
    if (fresh != nullptr)
      check_equal("fresh controller stream accepts PCM", co_await fresh->write(source, 4), 4);
    else
      check("reopened controller descriptor resolves", false);
    contender.destroy();
  }
}

sync<void> audio_path_matching() {
  KPRINT("[playback-state] CASE audio pathname helper requires exact absolute name\n");
  check("exact absolute audio path matches", impl::AudioOpenController::matches_path("/dev/audio0"));
  const char *const rejected[] = {
      "", "/", "/dev", "/dev/", "/dev/audio", "/dev/audio1",
      "/dev/audio01", "/dev/audio0/", "/dev/audio0x", "dev/audio0",
      "audio0", "/dev//audio0", "/dev/./audio0", "/DEV/audio0"};
  for (const char *path : rejected)
    check("nonexact audio pathname does not match", !impl::AudioOpenController::matches_path(path));
  char prefix[sizeof("/dev/audio0")];
  constexpr char exact[] = "/dev/audio0";
  for (uint64_t length = 0; length < sizeof(exact) - 1; ++length) {
    for (uint64_t i = 0; i < length; ++i)
      prefix[i] = exact[i];
    prefix[length] = '\0';
    check("every shortened audio pathname is rejected", !impl::AudioOpenController::matches_path(prefix));
  }
  co_return;
}

sync<void> audio_open_flags(MappedUserMemory &memory) {
  KPRINT("[playback-state] CASE audio open flags validate before reservation and forward cloexec\n");
  UserCopyContext context{memory};
  impl::AudioOpenController controller;
  impl::FileDescriptorTable table, contender;
  struct InvalidRequest {
    uint64_t flags;
    int64_t error;
  };
  const InvalidRequest invalid[] = {
      {Syscall::O_RDONLY, Syscall::EINVAL},
      {Syscall::O_RDWR, Syscall::EINVAL},
      {3, Syscall::EINVAL},
      {Syscall::O_WRONLY | Syscall::O_DIRECTORY, Syscall::ENOTDIR},
      {Syscall::O_RDONLY | Syscall::O_DIRECTORY, Syscall::ENOTDIR},
      {Syscall::O_WRONLY | Syscall::O_CREAT, Syscall::EINVAL},
      {Syscall::O_WRONLY | Syscall::O_EXCL, Syscall::EINVAL},
      {Syscall::O_WRONLY | Syscall::O_TRUNC, Syscall::EINVAL},
      {Syscall::O_WRONLY | Syscall::O_APPEND, Syscall::EINVAL},
      {Syscall::O_WRONLY | Syscall::O_DIRECT, Syscall::EINVAL},
      {Syscall::O_WRONLY | Syscall::O_NOATIME, Syscall::EINVAL},
      {Syscall::O_WRONLY | 00004000, Syscall::EINVAL}, // Linux O_NONBLOCK.
      {Syscall::O_WRONLY | (uint64_t{1} << 63), Syscall::EINVAL},
  };
  for (const auto &request : invalid) {
    check_equal("unsupported audio flags return documented error", controller.open_with_flags(table, request.flags), request.error);
    check("invalid audio open installs no descriptor", table.get(0) == nullptr);
    const auto fd = controller.open_with_flags(table, Syscall::O_WRONLY);
    check_equal("invalid flags leave gate available", fd, 0);
    if (fd >= 0)
      check("validation probe closes", co_await table.close(fd));
  }

  const uint64_t valid[] = {
      Syscall::O_WRONLY,
      Syscall::O_WRONLY | Syscall::O_CLOEXEC,
      Syscall::O_WRONLY | Syscall::O_NOFOLLOW,
      Syscall::O_WRONLY | Syscall::O_CLOEXEC | Syscall::O_NOFOLLOW,
  };
  for (uint64_t flags : valid) {
    const auto fd = controller.open_with_flags(table, flags);
    check_equal("supported audio flag combination opens", fd, 0);
    if (fd < 0)
      continue;
    auto retained = table.get(fd);
    check("flag-aware open installs audio output file", retained != nullptr && retained->type == impl::AUDIO && retained->wr && !retained->rd);
    if (retained == nullptr)
      continue;
    check_equal("flag-aware second independent open is busy", controller.open_with_flags(contender, Syscall::O_WRONLY), Syscall::EBUSY);
    for (const auto &request : invalid)
      check_equal("invalid flags precede busy check", controller.open_with_flags(contender, request.flags), request.error);
    auto *audio = static_cast<impl::AudioFile *>(retained.operator->());
    char *const source = memory.at(memory.base + 1);
    fill_user_frames(source, 200, 1);
    check_equal("flag-aware audio file accepts mapped PCM", co_await retained->write(source, 4), 4);
    check_equal("flag-aware write reserves one period", audio->snapshot().reserved_frames, period_frames);
    table.exec_triggered();
    if (flags & Syscall::O_CLOEXEC) {
      check("cloexec audio descriptor disappears on exec", table.get(fd) == nullptr);
    } else {
      check("unflagged audio descriptor survives exec", table.get(fd) != nullptr);
      check("unflagged audio stream remains accepting", audio->snapshot().phase == PlaybackState::Phase::ACCEPTING);
      check("unflagged audio descriptor closes explicitly", co_await table.close(fd));
    }
    co_await settle_closes();
    check("flag-aware final close stops retained file", audio->snapshot().phase == PlaybackState::Phase::STOPPED);
    check_equal("flag-aware final close rejects future writes", co_await retained->write(source, 4), Syscall::EPIPE);
    check_equal("flag-aware retained file keeps device busy", controller.open_with_flags(contender, Syscall::O_WRONLY), Syscall::EBUSY);
    retained = nullptr;
  }
  const auto fd = controller.open_with_flags(contender, Syscall::O_WRONLY);
  check_equal("all flag-aware retirements release reservation", fd, 0);
  if (fd >= 0)
    check("final flag-aware probe closes", co_await contender.close(fd));
}
} // namespace

async<void> kernel_main() {
  KPRINT("[playback-state] BEGIN cores=?\n", Dec(Sys::core_count));
  co_await fresh_state();
  co_await partial_grants();
  co_await release_wakes_waiter();
  co_await stop_cancels_waiters();
  co_await failure_cancels_waiters();
  co_await rearm_isolates_generations();
  co_await rearm_with_old_waiter();
  co_await buffered_copy_and_consume();
  co_await byte_adapter_test();
  co_await variable_single_frame();
  co_await variable_zero_and_control_errors();
  co_await variable_short_completion_wakes_writer();
  co_await variable_mixed_fifo();
  co_await variable_reuse_short_slot();
  co_await variable_oversized_retry();
  co_await buffered_completion_tickets();
  co_await buffered_fifo_wrap();
  co_await buffered_sequence_aba();
  co_await buffered_completion_wakes_writer();
  co_await buffered_stop_preserves_lease();
  co_await buffered_rearm_discards_ready();
  co_await buffered_failure_cancels_writer();
  auto *const user_memory = new MappedUserMemory();
  co_await user_copy_unaligned_owned(*user_memory);
  co_await user_copy_guard_faults(*user_memory);
  co_await user_copy_validation(*user_memory);
  co_await user_copy_oversized_retry(*user_memory);
  co_await user_copy_completion_wakes_writer(*user_memory);
  co_await user_copy_stop_and_generation(*user_memory);
  co_await user_copy_failure(*user_memory);
  co_await audio_file_contract(*user_memory);
  co_await audio_file_oversized_retry(*user_memory);
  co_await audio_file_guard_faults(*user_memory);
  co_await audio_file_owns_playback();
  co_await audio_file_serializes_writers(*user_memory);
  co_await audio_file_completion_handoff(*user_memory);
  co_await audio_file_stop_rearm_generation(*user_memory);
  co_await audio_file_failure(*user_memory);
  co_await descriptor_raii_ownership();
  co_await descriptor_table_lifecycle();
  co_await descriptor_table_teardown_and_limits();
  co_await audio_file_last_descriptor_close(*user_memory);
  co_await audio_controller_exclusive_ownership();
  co_await audio_controller_install_rollback_and_teardown();
  co_await audio_controller_blocked_writers(*user_memory);
  co_await audio_path_matching();
  co_await audio_open_flags(*user_memory);
  KPRINT("[playback-state] SUMMARY checks=? failures=?\n", Dec(checks), Dec(failures));
  impl::mark_system_done();
}
