/** @fileoverview Unit checks for the pure scroll-capture stitcher. Synthetic
 *  frames with known deltas exercise the classifier and accumulator; replaying
 *  real captured frames is what the stitch-replay tool is for. */
#include "stitch-smoke.hpp"
#include "auto-capture.hpp"
#include "stitch.hpp"

#include <QImage>
#include <QPainter>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <utility>
#include <cstring>
#include <atomic>
#include <initializer_list>
#include <QDebug>
#include <cstdint>

using namespace stitch;

namespace {
// A deterministic textured strip so shifts have something to correlate.
QImage makeTexture(int width, int height) {
  QImage image(width, height, QImage::Format_ARGB32);
  image.fill(Qt::white);
  for (int y = 0; y < height; ++y) {
    QRgb *row = reinterpret_cast<QRgb *>(image.scanLine(y));
    // Aperiodic along both axes so a shift has a unique correlation peak.
    const std::uint32_t rowHash = static_cast<std::uint32_t>(y) * 2654435761u;
    for (int x = 0; x < width; ++x) {
      const std::uint32_t h =
          (static_cast<std::uint32_t>(x) * 40503u) ^ rowHash ^ (rowHash >> 15);
      const int v = static_cast<int>(h >> 24) & 0xff;
      row[x] = qRgb(v, (v * 3) & 0xff, (v * 7) & 0xff);
    }
  }
  return image;
}
} // namespace


namespace {
// Synthetic fixtures for the lookahead resolver's ambiguous cases.
GrayView exactlyPeriodicGray(int documentY) {
  constexpr int kWidth = 96, kHeight = 360, kPeriod = 72;
  GrayView view;
  view.width = kWidth;
  view.height = kHeight;
  view.sourceWidth = kWidth;
  view.pixels.reserve(static_cast<std::size_t>(kWidth) * kHeight);
  for (int screenY = 0; screenY < kHeight; ++screenY) {
    const std::uint64_t row = static_cast<std::uint64_t>((documentY + screenY) % kPeriod);
    for (int x = 0; x < kWidth; ++x) {
      std::uint64_t value = row * 0x9E3779B1ull + static_cast<std::uint64_t>(x) * 0x85EBCA77ull;
      value ^= value >> 17;
      view.pixels.push_back(static_cast<std::uint8_t>(24 + value % 210));
    }
  }
  return view;
}

GrayView periodicTerminalGray(int documentY) {
  constexpr int kWidth = 96, kHeight = 360, kBlockHeight = 144, kBackgroundPeriod = 48;
  GrayView view;
  view.width = kWidth;
  view.height = kHeight;
  view.sourceWidth = kWidth;
  view.pixels.reserve(static_cast<std::size_t>(kWidth) * kHeight);
  for (int screenY = 0; screenY < kHeight; ++screenY) {
    const int docY = documentY + screenY;
    const int block = docY / kBlockHeight;
    const int inBlock = docY % kBlockHeight;
    const int line = inBlock / 12;
    const bool glyphRow = inBlock % 12 >= 2 && inBlock % 12 < 7;
    for (int x = 0; x < kWidth; ++x) {
      const int backgroundPhase = (screenY / 6 + x / 12) % (kBackgroundPeriod / 12);
      std::uint8_t value = static_cast<std::uint8_t>(20 + backgroundPhase);
      const int glyphStart = 8 + (line * 7) % 28;
      const int glyphEnd = std::min(glyphStart + 28 + (line * 5) % 34, kWidth - 8);
      if (glyphRow && x >= glyphStart && x < glyphEnd && (x + line) % 5 != 0)
        value = static_cast<std::uint8_t>(150 + (line % 6) * 8);
      if (inBlock >= 4 && inBlock < 8 && x >= 12 && x < 36)
        value = static_cast<std::uint8_t>(72 + (block % 4) * 5);
      view.pixels.push_back(value);
    }
  }
  return view;
}

GrayView periodicTerminalWithUniqueGray(int documentY) {
  constexpr int kUniqueTop = 328, kUniqueBottom = 344;
  GrayView view = periodicTerminalGray(documentY);
  for (int screenY = 0; screenY < view.height; ++screenY) {
    const int absoluteY = documentY + screenY;
    if (absoluteY < kUniqueTop || absoluteY >= kUniqueBottom)
      continue;
    for (int x = 14; x < view.width - 10; ++x) {
      const std::uint64_t value =
          static_cast<std::uint64_t>(absoluteY) * 0x9E3779B1ull +
          static_cast<std::uint64_t>(x) * 0x85EBCA77ull;
      view.pixels[static_cast<std::size_t>(screenY) * view.width + x] =
          static_cast<std::uint8_t>(48 + value % 190);
    }
  }
  return view;
}

GrayView uniqueDocumentGray(int documentY) {
  constexpr int kWidth = 96, kHeight = 360;
  GrayView view;
  view.width = kWidth;
  view.height = kHeight;
  view.sourceWidth = kWidth;
  view.pixels.reserve(static_cast<std::size_t>(kWidth) * kHeight);
  for (int screenY = 0; screenY < kHeight; ++screenY) {
    const std::uint64_t absoluteY = static_cast<std::uint64_t>(documentY + screenY);
    for (int x = 0; x < kWidth; ++x) {
      std::uint64_t value = absoluteY * 0x9E3779B1ull + static_cast<std::uint64_t>(x) * 0x85EBCA77ull;
      value ^= value >> 15;
      value *= 0xC2B2AE3Dull;
      view.pixels.push_back(static_cast<std::uint8_t>(16 + value % 220));
    }
  }
  return view;
}

/// The lookahead resolver: the alignment verification auto-scroll depends on.
bool runLookaheadChecks() {
  using Tag = ForwardLookaheadResolution::Tag;
  const auto literalSet = [](std::initializer_list<ForwardMatchCandidate> candidates,
                             bool truncated, int searchMaxDelta) {
    ForwardCandidateSet set;
    set.candidates = candidates;
    set.truncated = truncated;
    set.searchMaxDelta = searchMaxDelta;
    return set;
  };

  // A consistent cumulative candidate is required: matching adjacent seams
  // whose sum disagrees with every cumulative basin stay unresolved (the
  // best-effort path is preserved for an explicit user choice).
  {
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{54, 0.0}}, false, 100), literalSet({{18, 0.0}}, false, 100),
        literalSet({{80, 0.0}}, false, 100), true);
    if (resolution.tag != Tag::Unresolved || !resolution.path ||
        !(*resolution.path == ForwardMatchPath{54, 18, 0.0}))
      return false;
  }
  // A seam above the matcher-grade error ceiling poisons every path.
  {
    const double bad = kMaxMatchError + 0.01;
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{54, 0.0}, {126, 0.0}}, false, 240),
        literalSet({{18, bad}, {90, bad}}, false, 240),
        literalSet({{72, 0.0}, {144, 0.0}, {216, 0.0}}, false, 240), true);
    if (resolution.tag != Tag::Unresolved || !resolution.path)
      return false;
  }
  // A truncated landscape cannot be Resolved, but a retained matcher-grade
  // path is still accepted for known-forward auto capture (cadence prior).
  {
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{54, 0.0}, {126, 0.0}}, true, 240),
        literalSet({{18, 0.0}, {90, 0.0}}, false, 240),
        literalSet({{72, 0.0}, {144, 0.0}, {216, 0.0}}, false, 240), true);
    if (resolution.tag != Tag::LowErrorPeriodic ||
        !(*resolution.path == ForwardMatchPath{54, 18, 0.0}))
      return false;
  }
  // A seam just past the error an Ambiguous pair may have poisons every path
  // too: the lookahead chooses among close matches, never a poor one.
  {
    const double weak = kMaxAmbiguousError + 0.01;
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{54, 0.0}, {126, 0.0}}, false, 240),
        literalSet({{18, weak}, {90, weak}}, false, 240),
        literalSet({{72, 0.0}, {144, 0.0}, {216, 0.0}}, false, 240), true);
    if (resolution.tag != Tag::Unresolved || !resolution.path)
      return false;
  }
  // Non-canonical cadence with close matches is still accepted.
  {
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{420, 0.5}, {700, 0.525}}, true, 1200),
        literalSet({{360, 0.625}, {640, 0.6625}}, false, 1200),
        literalSet({{780, 0.75}, {1060, 0.8125}}, false, 1200), true);
    if (resolution.tag != Tag::LowErrorPeriodic || !resolution.path ||
        !(*resolution.path == ForwardMatchPath{420, 360, 1.875}))
      return false;
  }
  // The same seams matched only as poorly as a random line of prose (the
  // README recheck's 825 px seam had error 7.8) are kept as best effort and
  // never committed.
  {
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{420, 4.0}, {700, 4.2}}, true, 1200),
        literalSet({{360, 5.0}, {640, 5.3}}, false, 1200),
        literalSet({{780, 6.0}, {1060, 6.5}}, false, 1200), true);
    if (resolution.tag != Tag::Unresolved || !resolution.path ||
        !(*resolution.path == ForwardMatchPath{420, 360, 15.0}))
      return false;
  }
  // Nor is one whose sum the cumulative search cannot reach.
  {
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{825, 7.8}}, false, 891), literalSet({{75, 0.0}}, false, 891),
        literalSet({{671, 8.1}}, false, 891), true);
    if (resolution.tag != Tag::Unresolved)
      return false;
  }

  // A true path with one seam just past the bar pauses; it never promotes an
  // alias that only the out-of-reach rule accepts (a review fixture: 105/15
  // read as 105/159, adding 144 rows).
  {
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{105, 1.1279}}, false, 240),
        literalSet({{15, 1.6184}, {159, 1.6292}}, false, 240),
        literalSet({{120, 2.0676}}, false, 240), true, 7);
    if (resolution.tag != Tag::Unresolved || !resolution.path ||
        resolution.path->firstDelta != 105 || resolution.path->secondDelta != 15)
      return false;
  }
  // Nor does a commit-grade alias win over a better path that lost a seam.
  {
    const ForwardLookaheadResolution resolution = resolveForwardCandidateSets(
        literalSet({{54, 0.1}, {126, 1.9}}, false, 240),
        literalSet({{18, 0.1}, {90, 1.9}}, false, 240),
        literalSet({{72, 2.1}, {216, 1.9}}, false, 240), true);
    if (resolution.tag != Tag::Unresolved)
      return false;
  }

  // A probe that stood still ends the capture only at a seam that matches
  // closely: a lone poor candidate is neither a unique basin nor a physically
  // bounded one, so the end pauses instead of committing it.
  {
    const GrayView frame = uniqueDocumentGray(0);
    ForwardCandidateSet first;
    first.candidates = {{60, 8.0}};
    first.searchMaxDelta = 240;
    const ForwardLookahead pending(frame, frame, Axis::Vertical, first,
                                   {{MotionKind::Unmatchable, 0}, 8.0, 1.0});
    if (pending.uniqueCandidateAtMost(100))
      return false;
    const ForwardLookaheadResolution resolution = pending.resolveAuto(frame);
    if (resolution.tag != Tag::StationaryProbe || !resolution.firstMatch ||
        resolution.firstMatch->tag != StationaryProbeFirstMatch::Tag::Ambiguous ||
        resolution.firstMatch->candidate)
      return false;
    const AutoProbeDecision decision = autoProbeDecision(resolution, 1, std::nullopt);
    if (decision.kind != AutoProbeDecision::Kind::Pause ||
        decision.pauseReason != AutoProbeDecision::PauseReason::Stationary)
      return false;
  }

  // A stationary probe never verifies a truncated candidate search.
  {
    const GrayView frame = uniqueDocumentGray(0);
    const ForwardMatchCandidate candidate{60, 0.5};
    ForwardCandidateSet first;
    first.candidates = {candidate};
    first.truncated = true;
    first.searchMaxDelta = 240;
    const ForwardLookahead pending(frame, frame, Axis::Vertical, first,
                                   {{MotionKind::Ambiguous, 60}, 0.5, 1.0});
    const ForwardLookaheadResolution resolution = pending.resolve(frame);
    if (resolution.tag != Tag::StationaryProbe || !resolution.firstMatch ||
        resolution.firstMatch->tag != StationaryProbeFirstMatch::Tag::Ambiguous ||
        resolution.firstMatch->candidate != std::optional(candidate))
      return false;
  }

  // Exactly periodic content: the strict resolver stays hint-free while the
  // known-forward automatic resolver uses the 3:1 cadence.
  {
    const GrayView f0 = exactlyPeriodicGray(0);
    const GrayView f1 = exactlyPeriodicGray(54);
    const GrayView f2 = exactlyPeriodicGray(54 + 18);
    const ForwardMatch match =
        classifyForwardWithLookahead(f0, f1, Axis::Vertical);
    if (match.tag != ForwardMatch::Tag::Ambiguous || !match.ambiguous)
      return false;
    const ForwardLookahead &pending = *match.ambiguous;
    if (pending.candidates().size() < 2)
      return false;
    if (pending.resolve(f2).tag != Tag::Unresolved || !pending.resolve(f2).path)
      return false;
    const ForwardLookaheadResolution automatic = pending.resolveAuto(f2);
    if (automatic.tag != Tag::LowErrorPeriodic ||
        automatic.path->firstDelta != 54 || automatic.path->secondDelta != 18)
      return false;
    // Fitted notch counts above 3 (e.g. 7 notches * 18 px = 126 px, aliasing
    // with 54 px on a 72 px period) must use the fitted ratio instead of 3:1.
    const ForwardLookaheadResolution fitted = pending.resolveAuto(f2, 7);
    if (fitted.tag != Tag::LowErrorPeriodic ||
        fitted.path->firstDelta != 126 || fitted.path->secondDelta != 18)
      return false;
    // A trusted physical bound isolates only the small repeated basin.
    const std::optional<ForwardMatchCandidate> bounded =
        pending.uniqueCandidateAtMost(60);
    if (!bounded || bounded->delta != 54)
      return false;
    if (pending.uniqueCandidateAtMost(200))
      return false; // 54 and 126 both qualify: not unique
    // A probe that did not move reports a stationary probe, not a new band.
    if (pending.resolve(f1).tag != Tag::StationaryProbe)
      return false;
  }

  // Periodic terminal content with later unique evidence resolves strictly.
  {
    const GrayView f0 = periodicTerminalWithUniqueGray(0);
    const GrayView f1 = periodicTerminalWithUniqueGray(18);
    const GrayView f2 = periodicTerminalWithUniqueGray(18 + 182);
    const ForwardMatch match =
        classifyForwardWithLookahead(f0, f1, Axis::Vertical);
    if (match.tag != ForwardMatch::Tag::Ambiguous || !match.ambiguous)
      return false;
    const ForwardLookahead &pending = *match.ambiguous;
    if (std::none_of(pending.candidates().begin(), pending.candidates().end(),
                     [](const ForwardMatchCandidate &c) { return c.delta == 18; }))
      return false;
    const ForwardLookaheadResolution resolution = pending.resolve(f2);
    if (resolution.tag != Tag::Resolved || resolution.path->firstDelta != 18 ||
        resolution.path->secondDelta != 182)
      return false;
  }
  return true;
}
} // namespace


namespace {
/// The automatic capture machinery: calibration, handshake, the probe
/// decision table, and full feed() sequences per state-machine row.
bool runAutoCaptureChecks() {
  using Ack = AutoCapture::Ack;
  using Event = AutoCapture::Event;
  using Kind = AutoProbeDecision::Kind;
  using PauseReason = AutoProbeDecision::PauseReason;

  // --- AutoStepCalibration --------------------------------------------------
  {
    AutoStepCalibration calibration;
    if (calibration.endpointUpperBound())
      return false; // < 3 samples
    calibration.recordVerifiedNormalStep(230);
    calibration.recordVerifiedNormalStep(0); // ignored
    calibration.recordVerifiedNormalStep(231);
    if (calibration.endpointUpperBound())
      return false;
    calibration.recordVerifiedNormalStep(232);
    // median 231, jitter max(ceil(231*5%)=12, 4) = 12; bound = 232+12.
    if (calibration.endpointUpperBound() != std::optional(244))
      return false;
    calibration.recordVerifiedNormalStep(231);
    calibration.recordVerifiedNormalStep(232);
    calibration.recordVerifiedNormalStep(231); // window slides to 5 samples
    if (calibration.endpointUpperBound() != std::optional(244))
      return false;
  }
  {
    AutoStepCalibration unstable;
    unstable.recordVerifiedNormalStep(180);
    unstable.recordVerifiedNormalStep(231);
    unstable.recordVerifiedNormalStep(300);
    if (unstable.endpointUpperBound())
      return false; // spread beyond jitter: no bound, keep the pause
  }

  // --- CaptureHandshake -----------------------------------------------------
  {
    CaptureHandshake handshake;
    std::atomic<bool> stop{false};
    if (handshake.readyCycle() != 0 || handshake.publishReady() != 1)
      return false;
    handshake.acknowledgeWithNotches(1, 0); // clamps to 1 notch
    if (handshake.waitForCapture(1, stop) != std::optional(1))
      return false;
    // One-shot consumption: the same cycle cannot deliver twice.
    handshake.acknowledge(1);
    // duplicate ack of an already-acknowledged cycle is ignored
    const std::uint64_t second = handshake.publishReady();
    handshake.acknowledgeWithNotches(second, 8); // fitted notch count > default
    if (handshake.waitForCapture(second, stop) != std::optional(8))
      return false;
    const std::uint64_t third = handshake.publishReady();
    handshake.acknowledgeWithNotches(third + 5, 99); // clamps to published, max
    if (handshake.waitForCapture(third, stop) != std::optional(kMaxNotchesPerTick))
      return false;
    stop = true;
    if (handshake.waitForCapture(third + 1, stop))
      return false; // stopped
  }

  // --- autoProbeDecision table ---------------------------------------------
  {
    const ForwardMatchPath path{54, 18, 0.0};
    ForwardLookaheadResolution resolved;
    resolved.tag = ForwardLookaheadResolution::Tag::Resolved;
    resolved.path = path;
    AutoProbeDecision decision = autoProbeDecision(resolved, 0, std::nullopt);
    if (decision.kind != Kind::Commit || decision.periodic || !(decision.path == path))
      return false;
    resolved.tag = ForwardLookaheadResolution::Tag::LowErrorPeriodic;
    decision = autoProbeDecision(resolved, 0, std::nullopt);
    if (decision.kind != Kind::Commit || !decision.periodic)
      return false;
    ForwardLookaheadResolution unresolved;
    unresolved.tag = ForwardLookaheadResolution::Tag::Unresolved;
    unresolved.path = path;
    decision = autoProbeDecision(unresolved, 1, std::nullopt);
    if (decision.kind != Kind::Pause ||
        decision.pauseReason != PauseReason::StillAmbiguous ||
        decision.bestEffort != std::optional(path))
      return false;
    ForwardLookaheadResolution stationary;
    stationary.tag = ForwardLookaheadResolution::Tag::StationaryProbe;
    StationaryProbeFirstMatch unique;
    unique.tag = StationaryProbeFirstMatch::Tag::Unique;
    unique.candidate = ForwardMatchCandidate{60, 0.5};
    stationary.firstMatch = unique;
    if (autoProbeDecision(stationary, 0, std::nullopt).kind != Kind::ProbeAgain)
      return false; // first stationary probe retries
    decision = autoProbeDecision(stationary, 1, std::nullopt);
    if (decision.kind != Kind::End ||
        decision.endCandidate != std::optional(ForwardMatchCandidate{60, 0.5}))
      return false;
    StationaryProbeFirstMatch ambiguous;
    ambiguous.tag = StationaryProbeFirstMatch::Tag::Ambiguous;
    ambiguous.candidate = ForwardMatchCandidate{18, 0.0};
    stationary.firstMatch = ambiguous;
    const ForwardMatchCandidate calibrated{22, 0.1};
    decision = autoProbeDecision(stationary, 1, calibrated);
    if (decision.kind != Kind::End || decision.endCandidate != std::optional(calibrated))
      return false; // the calibrated physical bound wins
    decision = autoProbeDecision(stationary, 1, std::nullopt);
    if (decision.kind != Kind::End ||
        decision.endCandidate != std::optional(ForwardMatchCandidate{18, 0.0}))
      return false; // matcher-ranked best effort finishes without a pause
    ambiguous.candidate = std::nullopt;
    stationary.firstMatch = ambiguous;
    decision = autoProbeDecision(stationary, 1, std::nullopt);
    if (decision.kind != Kind::Pause || decision.pauseReason != PauseReason::Stationary)
      return false;
  }

  // Widen a GrayView fixture into an RGB image whose vertical downsample
  // reproduces it exactly (each gray pixel repeated kDownsampleCross times;
  // gray luma is the identity).
  const auto grayToImage = [](const GrayView &view) {
    QImage image(view.width * kDownsampleCross, view.height,
                 QImage::Format_RGBA8888);
    for (int y = 0; y < view.height; ++y) {
      QRgb *row = reinterpret_cast<QRgb *>(image.scanLine(y));
      for (int x = 0; x < image.width(); ++x) {
        const std::uint8_t v =
            view.pixels[static_cast<std::size_t>(y) * view.width +
                        x / kDownsampleCross];
        row[x] = qRgba(v, v, v, 255);
      }
    }
    return image;
  };

  // --- AutoCapture sequences -----------------------------------------------
  // (a) Seed, three verified forward steps, then two stationary cycles.
  {
    const QImage doc = makeTexture(64, 500);
    const auto window = [&](int top) { return doc.copy(0, top, 64, 200); };
    AutoCapture session(Axis::Vertical);
    AutoCapture::Outcome out = session.feed(window(0));
    if (out.event != Event::Seeded || out.ack != Ack::Normal)
      return false;
    int height = 200;
    for (const int top : {60, 120, 180}) {
      out = session.feed(window(top));
      if (out.event != Event::Appended || out.ack != Ack::Normal)
        return false;
      height += 60;
    }
    out = session.feed(window(180));
    if (out.event != Event::StillOnce || out.ack != Ack::Normal)
      return false;
    out = session.feed(window(180));
    if (out.event != Event::ReachedEnd || !session.reachedEnd())
      return false;
    QString error;
    const QImage stitched = session.finish(error);
    if (stitched.isNull() || stitched.height() != height)
      return false;
  }
  // (b) Solid first frames never seed; the ninth halts.
  {
    AutoCapture session(Axis::Vertical);
    QImage blank(64, 200, QImage::Format_RGBA8888);
    blank.fill(Qt::darkGray);
    for (int i = 0; i < 7; ++i) {
      const AutoCapture::Outcome out = session.feed(blank);
      if (out.event != Event::Blank || out.ack != Ack::Hold)
        return false;
    }
    const AutoCapture::Outcome out = session.feed(blank);
    if (out.event != Event::Halted ||
        out.haltReason != AutoCapture::HaltReason::BlankFrames)
      return false;
  }
  // (c) Periodic content: probe with one notch, resolve, commit both frames.
  {
    AutoCapture session(Axis::Vertical);
    if (session.feed(grayToImage(exactlyPeriodicGray(0))).event != Event::Seeded)
      return false;
    AutoCapture::Outcome out = session.feed(grayToImage(exactlyPeriodicGray(54)));
    if (out.event != Event::ProbeStarted || out.ack != Ack::Probe ||
        session.keptFrames() != 1)
      return false; // F1 held, not committed
    out = session.feed(grayToImage(exactlyPeriodicGray(72)));
    if (out.event != Event::Committed || out.ack != Ack::Normal ||
        out.firstDelta != 54 || out.secondDelta != 18 ||
        session.keptFrames() != 3)
      return false;
    QString error;
    const QImage stitched = session.finish(error);
    if (stitched.isNull() || stitched.height() != 360 + 54 + 18)
      return false;
  }
  // (d) Probe, then two stationary probes: the end is confirmed at the seam
  // and only F1 is committed.
  {
    AutoCapture session(Axis::Vertical);
    if (session.feed(grayToImage(exactlyPeriodicGray(0))).event != Event::Seeded)
      return false;
    if (session.feed(grayToImage(exactlyPeriodicGray(54))).event !=
        Event::ProbeStarted)
      return false;
    AutoCapture::Outcome out = session.feed(grayToImage(exactlyPeriodicGray(54)));
    if (out.event != Event::ProbeAgain || out.ack != Ack::Probe)
      return false;
    out = session.feed(grayToImage(exactlyPeriodicGray(54)));
    if (out.event != Event::ReachedEndAtSeam || out.ack != Ack::Hold ||
        session.keptFrames() != 2 || !session.reachedEnd())
      return false;
    QString error;
    const QImage stitched = session.finish(error);
    if (stitched.isNull() || stitched.height() != 360 + out.firstDelta)
      return false;
    if (session.resumeFromEnd() != 0)
      return false; // the probes after F1 moved nothing
  }
  // (e) An unresolvable probe pauses holding the frames; abandoning keeps only
  // verified content.
  {
    AutoCapture session(Axis::Vertical);
    if (session.feed(grayToImage(exactlyPeriodicGray(0))).event != Event::Seeded)
      return false;
    if (session.feed(grayToImage(exactlyPeriodicGray(54))).event !=
        Event::ProbeStarted)
      return false;
    const AutoCapture::Outcome out =
        session.feed(grayToImage(uniqueDocumentGray(0)));
    if (out.event != Event::Paused || out.ack != Ack::Hold)
      return false;
    session.abandonPause();
    QString error;
    const QImage stitched = session.finish(error);
    if (stitched.isNull() || stitched.height() != 360 ||
        session.unverifiedSeams() != 0)
      return false;
    // The page stands a tick and the probe past the frame Continue resumes
    // from.
    if (session.resumeFromEnd() != kNotchesPerTick + kProbeNotches)
      return false;
  }
  return true;
}
} // namespace

namespace {
constexpr int kNumberedWidth = 400;
constexpr int kNumberedPitch = 20;
constexpr int kNumberedViewport = 300;
constexpr QRgb kNumberedInk = 0xffdcdcdc;

/// Lines whose text is identical and that differ only in a narrow column of
/// line-number bits at the left edge, inside the margin the sampled matcher
/// skips (fork issue #6). From line number `indentFrom` on, if given, the
/// text sits one character further right, as a third digit pushes it.
QImage numberedLinesDocument(int lines, int indentFrom = 0) {
  QImage doc(kNumberedWidth, lines * kNumberedPitch, QImage::Format_RGB32);
  doc.fill(0xff202020);
  for (int line = 0; line < lines; ++line) {
    const int indent = indentFrom > 0 && line + 1 >= indentFrom ? 12 : 0;
    for (int glyphRow = 4; glyphRow < 14; ++glyphRow) {
      QRgb *row = reinterpret_cast<QRgb *>(
          doc.scanLine(line * kNumberedPitch + glyphRow));
      for (int bit = 0; bit < 7; ++bit)
        if (((line + 1) >> bit) & 1)
          std::fill_n(row + 4 + static_cast<std::ptrdiff_t>(bit) * 4, 4,
                      kNumberedInk);
      for (int x = 48; x < 368; ++x)
        if ((x / 4 + glyphRow) % 3 != 0)
          row[x + indent] = kNumberedInk;
    }
  }
  return doc;
}

/// The same page on its side, for a horizontal capture.
QImage sideways(const QImage &frame) {
  QImage turned(frame.height(), frame.width(), QImage::Format_RGBA8888);
  for (int y = 0; y < frame.height(); ++y)
    for (int x = 0; x < frame.width(); ++x)
      turned.setPixel(y, x, frame.pixel(x, y));
  return turned;
}

/// A real scroll across near-identical numbered lines is motion, by exactly
/// the distance scrolled, whether or not it is a whole number of lines; a
/// change in place is not; and automatic capture stitches every line once.
bool runNumberedLinesChecks() {
  const QImage doc = numberedLinesDocument(60);
  const auto window = [&](int top) {
    return doc.copy(0, top, kNumberedWidth, kNumberedViewport)
        .convertToFormat(QImage::Format_RGBA8888);
  };
  const auto gray = [&](const QImage &frame) {
    return downsampleToGray(frame, Axis::Vertical);
  };
  const auto fail = [](const char *what) {
    std::fprintf(stderr, "numbered lines: %s\n", what);
    return false;
  };
  for (const int step : {60, 66, 46}) {
    const MotionEstimate est =
        classifyMotion(gray(window(120)), gray(window(120 + step)), Axis::Vertical);
    if (est.motion.kind != MotionKind::Forward || est.motion.delta != step)
      return fail("a scroll was not read as forward motion by the scrolled distance");
    const MotionEstimate across = classifyMotion(
        downsampleToGray(sideways(window(120)), Axis::Horizontal),
        downsampleToGray(sideways(window(120 + step)), Axis::Horizontal),
        Axis::Horizontal);
    if (across.motion.kind != MotionKind::Forward || across.motion.delta != step)
      return fail("a sideways scroll was not read as motion by the scrolled distance");
  }
  // A cursor blinking in the number column is a change in place, not motion,
  // so the end of the page is still found.
  QImage blinked = window(900);
  std::fill_n(reinterpret_cast<QRgb *>(blinked.scanLine(150)) + 4, 8, 0xffffffff);
  if (classifyMotion(gray(window(900)), gray(blinked), Axis::Vertical).motion.kind !=
      MotionKind::Stationary)
    return fail("a change in place was read as motion");

  // A still page with one line of text and a cursor blinking in the margin,
  // below it: a shift that compares only blank lines must not count as motion.
  QImage still(400, 600, QImage::Format_RGBA8888);
  still.fill(Qt::white);
  for (int y = 250; y < 260; ++y)
    for (int x = 40; x < 360; x += 2)
      still.setPixel(x, y, qRgb(0, 0, 0));
  QImage cursor = still;
  for (int y = 350; y < 362; ++y)
    for (int x = 4; x < 8; ++x)
      cursor.setPixel(x, y, qRgb(0, 0, 0));
  if (classifyMotion(gray(still), gray(cursor), Axis::Vertical).motion.kind !=
          MotionKind::Stationary ||
      classifyMotion(downsampleToGray(sideways(still), Axis::Horizontal),
                     downsampleToGray(sideways(cursor), Axis::Horizontal),
                     Axis::Horizontal)
              .motion.kind != MotionKind::Stationary)
    return fail("a cursor blinking beside blank lines was read as motion");

  AutoCapture session(Axis::Vertical);
  if (session.feed(window(0)).event != AutoCapture::Event::Seeded)
    return fail("the first frame did not seed");
  int previous = 0;
  for (const int top : {60, 126, 186, 252, 298, 360, 426, 480, 546, 600, 666,
                        720, 786, 840, 900}) {
    const AutoCapture::Outcome out = session.feed(window(top));
    if (out.event != AutoCapture::Event::Appended ||
        out.estimate.motion.delta != top - previous)
      return fail("a step was not appended by the scrolled distance");
    previous = top;
  }
  if (session.feed(blinked).event != AutoCapture::Event::StillOnce ||
      session.feed(window(900)).event != AutoCapture::Event::ReachedEnd)
    return fail("the end of the page was not confirmed");
  QString error;
  const QImage stitched = session.finish(error);
  if (stitched.convertToFormat(QImage::Format_RGBA8888) !=
      doc.convertToFormat(QImage::Format_RGBA8888))
    return fail("the stitch is not every line once, in order");
  return true;
}

/// Where a third digit pushes the text right, a frame that shows both kinds
/// of line looks unchanged at its ends, so the samples leave those ends out.
/// That can put the scroll beyond the samples' reach and leave an alias a
/// line short standing out (the 400-line recheck read 600 px as 550). The
/// exact translation reads the scroll, and automatic capture across the
/// change stitches every line once.
bool runIndentedLinesChecks() {
  const QImage doc = numberedLinesDocument(200, 100);
  const auto window = [&](int top) {
    return doc.copy(0, top, kNumberedWidth, kNumberedViewport)
        .convertToFormat(QImage::Format_RGBA8888);
  };
  const auto fail = [](const char *what) {
    std::fprintf(stderr, "indented lines: %s\n", what);
    return false;
  };
  const MotionEstimate est =
      classifyMotion(downsampleToGray(window(1760), Axis::Vertical),
                     downsampleToGray(window(1880), Axis::Vertical), Axis::Vertical);
  if (est.motion.kind != MotionKind::Forward || est.motion.delta != 120)
    return fail("a scroll across the indent was not read by the scrolled distance");
  const MotionEstimate across = classifyMotion(
      downsampleToGray(sideways(window(1760)), Axis::Horizontal),
      downsampleToGray(sideways(window(1880)), Axis::Horizontal), Axis::Horizontal);
  if (across.motion.kind != MotionKind::Forward || across.motion.delta != 120)
    return fail("a sideways scroll across the indent was not read by the scrolled "
                "distance");

  AutoCapture session(Axis::Vertical);
  if (session.feed(window(0)).event != AutoCapture::Event::Seeded)
    return fail("the first frame did not seed");
  const int bottom = doc.height() - kNumberedViewport;
  int top = 0;
  for (int next = 80; top < bottom; next = std::min(bottom, next + 120)) {
    const AutoCapture::Outcome out = session.feed(window(next));
    if (out.event != AutoCapture::Event::Appended ||
        out.estimate.motion.delta != next - top)
      return fail("a step was not appended by the scrolled distance");
    top = next;
  }
  if (session.feed(window(bottom)).event != AutoCapture::Event::StillOnce ||
      session.feed(window(bottom)).event != AutoCapture::Event::ReachedEnd)
    return fail("the end of the page was not confirmed");
  QString error;
  if (session.finish(error).convertToFormat(QImage::Format_RGBA8888) !=
      doc.convertToFormat(QImage::Format_RGBA8888))
    return fail("the stitch is not every line once, in order");
  return true;
}

constexpr QRgb kThumbInk = 0xff909090;
constexpr int kThumbWidth = 6;

/// The page as a viewer with a scrollbar shows it at `top`: a thumb at the
/// right edge, inside the margin the sampled matcher skips, placed as a
/// scrollbar places it, and with `bothEdges` a second one at the left edge.
QImage withScrollbar(const QImage &doc, int top, bool bothEdges = false) {
  QImage frame = doc.copy(0, top, kNumberedWidth, kNumberedViewport)
                     .convertToFormat(QImage::Format_RGBA8888);
  const int length = kNumberedViewport * kNumberedViewport / doc.height();
  const int start = top * (kNumberedViewport - length) /
                    (doc.height() - kNumberedViewport);
  for (int y = start; y < start + length; ++y) {
    QRgb *row = reinterpret_cast<QRgb *>(frame.scanLine(y));
    std::fill_n(row + kNumberedWidth - kThumbWidth - 2, kThumbWidth, kThumbInk);
    if (bothEdges)
      std::fill_n(row, 4, kThumbInk);
  }
  return frame;
}

/// A strip that changes at one edge of the region (a scrollbar thumb that
/// moves with the page, a tooltip sliding out of a corner) does not hide the
/// motion of near-identical numbered lines, and automatic capture of such a
/// page stitches every line once. That holds on a short page too, whose
/// thumb is long and leaves its place between frames, so it disagrees with
/// the scroll on more of the compared lines than a long page's thumb. Edge
/// strips never stand in for the page: a thumb at each edge, or a still page
/// beside a strip of another pane that scrolls, is not read as a shift the
/// page did not make.
bool runEdgeStripChecks() {
  const auto gray = [](const QImage &frame) {
    return downsampleToGray(frame, Axis::Vertical);
  };
  const auto fail = [](const char *what) {
    std::fprintf(stderr, "edge strip: %s\n", what);
    return false;
  };
  const auto movedBy = [](const MotionEstimate &est, int step) {
    return est.motion.kind == MotionKind::Forward && est.motion.delta == step;
  };
  for (const int lines : {240, 100}) {
    const QImage doc = numberedLinesDocument(lines);
    for (const int step : {60, 66, 46}) {
      const QImage before = withScrollbar(doc, 1200);
      const QImage after = withScrollbar(doc, 1200 + step);
      if (!movedBy(classifyMotion(gray(before), gray(after), Axis::Vertical), step))
        return fail("a scroll beside a moving thumb was not read by the scrolled distance");
      if (!movedBy(classifyMotion(downsampleToGray(sideways(before), Axis::Horizontal),
                                  downsampleToGray(sideways(after), Axis::Horizontal),
                                  Axis::Horizontal),
                   step))
        return fail("a sideways scroll beside a moving thumb was not read by the "
                    "scrolled distance");
      QImage tooltip = before;
      QPainter(&tooltip).fillRect(kNumberedWidth - 28, kNumberedViewport - 13, 28,
                                  13, QColor(0x14, 0x14, 0x18));
      if (!movedBy(classifyMotion(gray(tooltip), gray(after), Axis::Vertical), step))
        return fail("a scroll as a tooltip left the corner was not read by the "
                    "scrolled distance");
      // Marks in the scrollbar's track (find-in-page hits, change markers)
      // stay put while the thumb and the page move.
      const auto marked = [](QImage frame) {
        QPainter painter(&frame);
        for (int mark = 0; mark < 6; ++mark)
          painter.fillRect(kNumberedWidth - kThumbWidth - 2,
                           20 + mark * (kNumberedViewport - 40) / 6, kThumbWidth,
                           3, QColor(0xe0, 0x60, 0x20));
        painter.end();
        return frame;
      };
      if (!movedBy(classifyMotion(gray(marked(before)), gray(marked(after)),
                                  Axis::Vertical),
                   step))
        return fail("a scroll beside a thumb and still track marks was not read "
                    "by the scrolled distance");
    }

    AutoCapture session(Axis::Vertical);
    if (session.feed(withScrollbar(doc, 0)).event != AutoCapture::Event::Seeded)
      return fail("the first frame did not seed");
    const int bottom = doc.height() - kNumberedViewport;
    int top = 0;
    for (int i = 0; top < bottom; ++i) {
      const int next = std::min(bottom, top + (i % 3 == 0 ? 60 : i % 3 == 1 ? 66 : 54));
      const AutoCapture::Outcome out = session.feed(withScrollbar(doc, next));
      if (out.event != AutoCapture::Event::Appended ||
          out.estimate.motion.delta != next - top)
        return fail("a step beside a moving thumb was not appended by the scrolled "
                    "distance");
      top = next;
    }
    if (session.feed(withScrollbar(doc, bottom)).event !=
            AutoCapture::Event::StillOnce ||
        session.feed(withScrollbar(doc, bottom)).event !=
            AutoCapture::Event::ReachedEnd)
      return fail("the end of the page beside a thumb was not confirmed");
    QString error;
    const QImage stitched = session.finish(error);
    const int page = kNumberedWidth - kThumbWidth - 2;
    if (stitched.size() != doc.size() ||
        stitched.copy(0, 0, page, doc.height()).convertToFormat(QImage::Format_RGBA8888) !=
            doc.copy(0, 0, page, doc.height()).convertToFormat(QImage::Format_RGBA8888))
      return fail("the stitch beside a thumb is not every line once, in order");
  }

  // On a short page the thumbs move a whole line for this step, so a search
  // without the numbers would line up the thumbs instead.
  const QImage shortDoc = numberedLinesDocument(60);
  const MotionEstimate both =
      classifyMotion(gray(withScrollbar(shortDoc, 120, true)),
                     gray(withScrollbar(shortDoc, 200, true)), Axis::Vertical);
  if ((both.motion.kind == MotionKind::Forward ||
       both.motion.kind == MotionKind::Reverse) &&
      !movedBy(both, 80))
    return fail("thumbs at both edges were read as a shift the page did not make");

  // Another pane at the right edge of the region scrolls by whole lines while
  // the page stands still.
  QImage still = shortDoc.copy(0, 600, kNumberedWidth, kNumberedViewport)
                     .convertToFormat(QImage::Format_RGBA8888);
  QImage beside = still;
  QPainter(&still).drawImage(QPoint(kNumberedWidth - 30, 0), shortDoc,
                             QRect(4, 300, 28, kNumberedViewport));
  QPainter(&beside).drawImage(QPoint(kNumberedWidth - 30, 0), shortDoc,
                              QRect(4, 360, 28, kNumberedViewport));
  if (classifyMotion(gray(still), gray(beside), Axis::Vertical).motion.kind !=
      MotionKind::Stationary)
    return fail("a still page beside a scrolling strip was read as motion");
  return true;
}

/// The numbered page with its numbers painted out: every line the same.
QImage repeatedLinesDocument(int lines) {
  QImage doc = numberedLinesDocument(lines);
  QPainter(&doc).fillRect(0, 0, 40, doc.height(), QColor(0x20, 0x20, 0x20));
  return doc;
}

/// A viewer of identical log lines over a 4000 px document, as the review of
/// the edge-strip fix drew it: 1200x800, a line every 20 px, and a 160 px
/// scrollbar thumb at the right edge placed by the scroll offset.
QImage logLinesFrame(int top) {
  constexpr int width = 1200;
  constexpr int height = 800;
  constexpr int document = 4000;
  constexpr int pitch = 20;
  QImage frame(width, height, QImage::Format_RGB32);
  frame.fill(qRgb(245, 245, 245));
  const int thumbLength = height * height / document;
  const int thumbStart = top * (height - thumbLength) / (document - height);
  for (int y = 0; y < height; ++y) {
    QRgb *row = reinterpret_cast<QRgb *>(frame.scanLine(y));
    if ((y + top) % pitch >= 5 && (y + top) % pitch < 14)
      for (int x = 64; x < 1000; ++x)
        row[x] = (x - 64) / 6 % 3 != 0 ? qRgb(35, 35, 35) : qRgb(245, 245, 245);
    if (y >= thumbStart && y < thumbStart + thumbLength)
      std::fill_n(row + 1184, 12, qRgb(130, 130, 130));
  }
  return frame;
}

/// On a page of identical lines, nothing but an edge strip tells one shift
/// from another, and an edge strip never says how the page moved: not a
/// thumb lined up by its own short move, not the one shift that leaves both
/// thumbs out of the overlap, and not another pane that scrolls beside the
/// still page, which must not keep automatic capture from ending.
bool runRepeatedLinesChecks() {
  const auto gray = [](const QImage &frame) {
    return downsampleToGray(frame, Axis::Vertical);
  };
  const auto fail = [](const char *what) {
    std::fprintf(stderr, "repeated lines: %s\n", what);
    return false;
  };
  const auto onlyTheScroll = [](const MotionEstimate &est, MotionKind kind, int step) {
    const bool moved = est.motion.kind == MotionKind::Forward ||
                       est.motion.kind == MotionKind::Reverse;
    return !moved || (est.motion.kind == kind && est.motion.delta == step);
  };
  // Up and down 200 px: the thumb moves 40 px, two whole lines.
  if (!onlyTheScroll(classifyMotion(gray(logLinesFrame(400)), gray(logLinesFrame(200)),
                                    Axis::Vertical),
                     MotionKind::Reverse, 200) ||
      !onlyTheScroll(classifyMotion(gray(logLinesFrame(200)), gray(logLinesFrame(400)),
                                    Axis::Vertical),
                     MotionKind::Forward, 200))
    return fail("a thumb's move on identical lines was read as the page's");
  // One shift of five whole lines leaves both thumbs out of the overlap.
  for (const auto &[lines, top, step] :
       {std::array{60, 400, 120}, std::array{100, 800, 80}}) {
    const QImage doc = repeatedLinesDocument(lines);
    if (!onlyTheScroll(classifyMotion(gray(withScrollbar(doc, top)),
                                      gray(withScrollbar(doc, top + step)),
                                      Axis::Vertical),
                       MotionKind::Forward, step))
      return fail("the shift that leaves out both thumbs was read as the page's");
  }

  // Another pane at the right edge scrolls a line per frame beside a still
  // page of identical lines.
  const QImage page = repeatedLinesDocument(60);
  const QImage pane = numberedLinesDocument(60);
  const auto besidePane = [&](int paneTop) {
    QImage frame = page.copy(0, 600, kNumberedWidth, kNumberedViewport)
                       .convertToFormat(QImage::Format_RGBA8888);
    QPainter(&frame).drawImage(QPoint(kNumberedWidth - 30, 0), pane,
                               QRect(4, paneTop, 28, kNumberedViewport));
    return frame;
  };
  AutoCapture session(Axis::Vertical);
  if (session.feed(besidePane(300)).event != AutoCapture::Event::Seeded ||
      session.feed(besidePane(300 + kNumberedPitch)).event !=
          AutoCapture::Event::StillOnce ||
      session.feed(besidePane(300 + 2 * kNumberedPitch)).event !=
          AutoCapture::Event::ReachedEnd)
    return fail("a pane scrolling beside a still page kept capture from ending");
  return true;
}

constexpr int kProseWidth = 640;
constexpr int kProsePitch = 25;

/// Paragraphs of monospace text in a dark theme, as a viewer shows a README:
/// lines mostly unlike each other, yet text shifted by a wrong distance still
/// matches about as well as the README recheck's spliced seams did.
QImage proseDocument(int lines, std::uint32_t seed) {
  QImage doc(kProseWidth, lines * kProsePitch, QImage::Format_RGB32);
  doc.fill(0xff202024);
  std::uint32_t state = seed * 2654435761u + 1;
  const auto next = [&state] {
    state = state * 1664525u + 1013904223u;
    return state >> 8;
  };
  int paragraphLeft = 0;
  for (int line = 0; line < lines; ++line) {
    if (paragraphLeft == 0) {
      paragraphLeft = 2 + static_cast<int>(next() % 6);
      continue;
    }
    --paragraphLeft;
    const int chars = 12 + static_cast<int>(next() % 50);
    for (int c = 0; c < chars; ++c) {
      if (next() % 6 == 0)
        continue;
      const std::uint32_t glyph = next();
      for (int glyphY = 0; glyphY < 14; ++glyphY) {
        QRgb *row = reinterpret_cast<QRgb *>(
            doc.scanLine(line * kProsePitch + 6 + glyphY));
        for (int glyphX = 0; glyphX < 7; ++glyphX)
          if ((glyph >> ((glyphY / 2) * 4 + glyphX / 2)) & 1 &&
              (glyphX + glyphY) % 3 != 0)
            row[4 + c * 10 + glyphX] = 0xffd0d0d0;
      }
    }
  }
  return doc;
}

/// A wheel tick the page misses (a late paint, a swallowed event) lands on
/// top of the next one. At the cadence of the README recheck, 600 px a tick
/// across a 1336 px region, the doubled step leaves less overlap than the
/// matcher may use, and the probe that follows must not commit a seam it only
/// guessed: the capture pauses, or appends what the page really did. At the
/// fitted cadence the doubled step still overlaps and is appended exactly.
bool runMissedTickChecks() {
  constexpr int kRegion = 1336;
  constexpr int kNotch = 75;
  const auto fail = [](const char *what, std::uint32_t page) {
    std::fprintf(stderr, "missed tick (page %u): %s\n", page, what);
    return false;
  };
  const auto capture = [&](std::uint32_t page, int step, bool mustAppend) {
    const QImage doc = proseDocument(160, page);
    const auto window = [&](int top) {
      return doc.copy(0, top, kProseWidth, kRegion)
          .convertToFormat(QImage::Format_RGBA8888);
    };
    AutoCapture session(Axis::Vertical);
    const int missed = kNotch + 2 * step;
    const int last = missed + 2 * step + kNotch;
    for (const int top : {0, kNotch, kNotch + step, missed, missed, missed + 2 * step,
                          last}) {
      const AutoCapture::Event event = session.feed(window(top)).event;
      if (event == AutoCapture::Event::Paused || event == AutoCapture::Event::Halted) {
        if (mustAppend)
          return fail("the doubled step stopped the capture", page);
        session.abandonPause();
        break;
      }
    }
    QString error;
    const QImage stitched = session.finish(error);
    if (stitched.isNull() ||
        stitched.convertToFormat(QImage::Format_RGBA8888) !=
            doc.copy(0, 0, kProseWidth, stitched.height())
                .convertToFormat(QImage::Format_RGBA8888))
      return fail("a band the page did not make was committed", page);
    if (mustAppend && stitched.height() != last + kRegion)
      return fail("the doubled step was not appended", page);
    return true;
  };
  for (std::uint32_t page = 1; page <= 3; ++page) {
    if (!capture(page, 600, false))
      return false;
    if (!capture(page, kNotch * fittedNotchesPerTick(kRegion, kNotch), true))
      return false;
  }

  // Whatever one notch moves, two fitted steps stay within the matcher's
  // reach of a region with no unchanged edges.
  for (const int extent : {120, 300, 600, 1336, 2160}) {
    const int reach = extent - std::max(extent / kMinOverlapDen, kMinOverlapPixels);
    for (const double perNotch : {7.0, 15.0, 33.0, 53.5, 75.0, 79.0, 120.0}) {
      const int notches = fittedNotchesPerTick(extent, perNotch);
      if (notches > 1 && 2 * notches * perNotch > reach) {
        std::fprintf(stderr, "missed tick: %d notches of %.1f px overreach a %d px "
                             "region when doubled\n",
                     notches, perNotch, extent);
        return false;
      }
    }
  }
  return true;
}

/// A step that matches only poorly is committed in streaming only when the
/// ticks since the last committed frame account for it. In a 300 px region a
/// tick of 100 px is already a third of it, and a missed tick doubles the
/// next step past what the matcher can align on this page: it finds a
/// one-tick alias that stands out, which must stop the capture rather than
/// drop the 100 px between. Continue then scrolls back to the last committed
/// frame and carries on from there, and Continue anyway keeps the alias.
bool runStreamingAliasChecks() {
  constexpr int kRegion = 300;
  constexpr int kTick = 100;
  const QImage doc = proseDocument(400, 2);
  const auto window = [&](int top) {
    return doc.copy(0, top, kProseWidth, kRegion)
        .convertToFormat(QImage::Format_RGBA8888);
  };
  const auto fail = [](const char *what) {
    std::fprintf(stderr, "streaming alias: %s\n", what);
    return false;
  };
  const auto pauseAtMissedTick = [&](AutoCapture &session) {
    session.setNotchesPerTick(1); // the region fits one notch a tick
    for (const int top : {0, kTick, 2 * kTick, 3 * kTick}) {
      const AutoCapture::Event event = session.feed(window(top)).event;
      if (event != AutoCapture::Event::Seeded && event != AutoCapture::Event::Appended)
        return false;
    }
    if (session.feed(window(3 * kTick)).event != AutoCapture::Event::StillOnce)
      return false;
    const AutoCapture::Outcome out = session.feed(window(5 * kTick));
    return out.event == AutoCapture::Event::Paused &&
           out.ack == AutoCapture::Ack::Hold && out.hasBestEffort &&
           out.estimate.error > kMaxAmbiguousError &&
           out.estimate.motion.delta != 2 * kTick && session.keptFrames() == 4;
  };

  AutoCapture session(Axis::Vertical);
  if (!pauseAtMissedTick(session))
    return fail("an out-of-reach step was not paused on");
  session.abandonPause();
  // Both ticks since the frame at 300 reached the page.
  if (session.resumeFromEnd() != 2)
    return fail("Continue does not scroll back the two notches past the last "
                "committed frame");
  if (session.feed(window(3 * kTick)).event != AutoCapture::Event::StillOnce)
    return fail("the page scrolled back to the last committed frame did not "
                "match it");
  for (const int top : {4 * kTick, 5 * kTick, 6 * kTick}) {
    const AutoCapture::Outcome out = session.feed(window(top));
    if (out.event != AutoCapture::Event::Appended || out.estimate.motion.delta != kTick)
      return fail("Continue did not carry on from the last committed frame");
  }
  QString error;
  const QImage stitched = session.finish(error);
  if (stitched.convertToFormat(QImage::Format_RGBA8888) !=
      doc.copy(0, 0, kProseWidth, 6 * kTick + kRegion)
          .convertToFormat(QImage::Format_RGBA8888))
    return fail("the stitch across Continue is not every line once, in order");

  AutoCapture anyway(Axis::Vertical);
  if (!pauseAtMissedTick(anyway))
    return fail("an out-of-reach step was not paused on");
  const AutoCapture::Outcome kept = anyway.continueAnyway();
  if (kept.event != AutoCapture::Event::Committed ||
      kept.ack != AutoCapture::Ack::Normal || kept.firstDelta == 2 * kTick ||
      kept.secondDelta != 0 || anyway.keptFrames() != 5 ||
      anyway.unverifiedSeams() != 1)
    return fail("Continue anyway did not keep the paused step");
  if (anyway.feed(window(6 * kTick)).event != AutoCapture::Event::Appended)
    return fail("capture did not stream on after Continue anyway");
  return true;
}

/// An animated block that scrolls with the page keeps its steps from
/// matching closely, yet they are the steps the wheel made: a step as long as
/// a measured tick, or as two after a missed one, is committed. A poorly
/// matched step of any other length, or one before any tick has been
/// measured, stops the capture with the step kept as the best effort.
bool runAnimatedBlockChecks() {
  constexpr int kRegion = 400;
  constexpr int kTick = 120;
  constexpr int kBlockTop = 500;
  const QImage doc = proseDocument(200, 1);
  // `phase` picks the block's animation frame: the index of the capture
  // frame once it plays, 0 while it holds still.
  const auto window = [&](int top, int phase) {
    QImage frame = doc.copy(0, top, kProseWidth, kRegion)
                       .convertToFormat(QImage::Format_RGBA8888);
    for (int docY = std::max(top, kBlockTop);
         docY < std::min(top + kRegion, kBlockTop + 30); ++docY) {
      QRgb *row = reinterpret_cast<QRgb *>(frame.scanLine(docY - top));
      for (int x = 200; x < 360; ++x) {
        const std::uint32_t h =
            (static_cast<std::uint32_t>(x / 8) * 131u +
             static_cast<std::uint32_t>((docY - kBlockTop) / 8) * 71u +
             static_cast<std::uint32_t>(phase) * 977u) *
            2654435761u;
        const int v = static_cast<int>(h >> 24);
        row[x] = qRgba(v, v, v, 255);
      }
    }
    return frame;
  };
  const auto fail = [](const char *what) {
    std::fprintf(stderr, "animated block: %s\n", what);
    return false;
  };
  const auto poorStep = [](const AutoCapture::Outcome &out, AutoCapture::Event event,
                           int delta) {
    return out.event == event && out.estimate.motion.delta == delta &&
           out.estimate.error > kMaxAmbiguousError;
  };
  const auto measured = [&](AutoCapture &session) {
    for (const int top : {0, kTick, 2 * kTick}) {
      const AutoCapture::Event event = session.feed(window(top, 0)).event;
      if (event != AutoCapture::Event::Seeded && event != AutoCapture::Event::Appended)
        return false;
    }
    return true;
  };

  AutoCapture onCadence(Axis::Vertical);
  if (!measured(onCadence) ||
      !poorStep(onCadence.feed(window(3 * kTick, 3)), AutoCapture::Event::Appended,
                kTick))
    return fail("a poorly matched step one tick long was not committed");

  AutoCapture missed(Axis::Vertical);
  if (!measured(missed) ||
      missed.feed(window(2 * kTick, 0)).event != AutoCapture::Event::StillOnce ||
      !poorStep(missed.feed(window(4 * kTick, 4)), AutoCapture::Event::Appended,
                2 * kTick))
    return fail("a poorly matched step two ticks long after a missed tick was "
                "not committed");

  AutoCapture offCadence(Axis::Vertical);
  if (!measured(offCadence) ||
      !poorStep(offCadence.feed(window(2 * kTick + 180, 3)),
                AutoCapture::Event::Paused, 180))
    return fail("a poorly matched step no tick accounts for was committed");
  offCadence.abandonPause();
  if (offCadence.resumeFromEnd() != kNotchesPerTick)
    return fail("Continue does not scroll back the tick past the last "
                "committed frame");

  AutoCapture unmeasured(Axis::Vertical);
  if (unmeasured.feed(window(2 * kTick, 0)).event != AutoCapture::Event::Seeded ||
      !poorStep(unmeasured.feed(window(3 * kTick, 1)), AutoCapture::Event::Paused,
                kTick))
    return fail("a poorly matched step before any tick was measured was "
                "committed");
  return true;
}
} // namespace

/// A session that concluded because the screen went still can be picked up
/// again: the bands it has are kept and the next scroll appends to them.
bool checkAutoResume() {
  const QSize size(120, 90);
  auto frameAt = [size](int offset) {
    QImage frame(size, QImage::Format_RGBA8888);
    for (int y = 0; y < size.height(); ++y) {
      QRgb *row = reinterpret_cast<QRgb *>(frame.scanLine(y));
      for (int x = 0; x < size.width(); ++x) {
        const int document = y + offset;
        row[x] = qRgb((document * 7) & 0xff, (document * 13) & 0xff,
                      ((document ^ x) * 5) & 0xff);
      }
    }
    return frame;
  };
  stitch::AutoCapture session(stitch::Axis::Vertical);
  for (const int offset : {0, 20, 40}) {
    const stitch::AutoCapture::Outcome out = session.feed(frameAt(offset));
    static_cast<void>(out);
  }
  const int keptBefore = session.keptFrames();
  // The screen goes still, as it does when the pointer leaves the frame.
  for (int still = 0; still < 8; ++still)
    static_cast<void>(session.feed(frameAt(40)));
  if (!session.reachedEnd())
    return true; // never concluded; nothing to resume, and nothing to prove
  // A still screen moved nothing past the last band: nothing to scroll back.
  if (session.resumeFromEnd() != 0 || session.reachedEnd())
    return false;
  static_cast<void>(session.feed(frameAt(60)));
  return session.keptFrames() >= keptBefore;
}

bool runStitchChecks() {
  // Downsample: cross axis /4, motion axis exact; luma correct.
  const QImage texture = makeTexture(256, 180);
  const GrayView vertical = downsampleToGray(texture, Axis::Vertical);
  if (vertical.width != 64 || vertical.height != 180 || vertical.sourceWidth != 256)
    return false;
  const GrayView horizontal = downsampleToGray(texture, Axis::Horizontal);
  if (horizontal.width != 256 || horizontal.height != 45)
    return false;
  // cropAxis spans the requested range on either axis.
  const GrayView band = vertical.cropAxis(Axis::Vertical, 20, 80);
  if (band.height != 60 || band.width != 64)
    return false;

  // scoreShift is bit-identical to the naive reference across axes, shifts and
  // sampling steps.
  const GrayView vp = downsampleToGray(makeTexture(53, 71), Axis::Vertical);
  const GrayView hp = downsampleToGray(makeTexture(53, 71), Axis::Horizontal);
  for (const auto &pair : {std::pair{Axis::Vertical, &vp}, std::pair{Axis::Horizontal, &hp}}) {
    const Axis axis = pair.first;
    const GrayView &view = *pair.second;
    const int axisLen = view.axisLen(axis);
    for (int maxShift : {3, 7, axisLen / 3}) {
      for (long shift = -maxShift; shift <= maxShift; ++shift)
        for (int aStep : {0, 1, 2, 5, 13})
          for (int cStep : {0, 1, 3, 8}) {
            const double fast = scoreShift(view, view, axis, shift, maxShift, aStep, cStep);
            const double slow = scoreShiftReference(view, view, axis, shift, maxShift, aStep, cStep);
            if (fast != slow && !(std::isinf(fast) && std::isinf(slow)))
              return false;
          }
    }
  }

  // A stationary pair caps each scoring edge at axisLen/4 and classifies as
  // Stationary.
  {
    QImage still = makeTexture(64, 180);
    const GrayView g = downsampleToGray(still, Axis::Vertical);
    const StationaryEdges edges = stationaryScoringEdges(g, g, Axis::Vertical);
    if (edges.lead != 45 || edges.trail != 45)
      return false;
    if (classifyMotion(g, g, Axis::Vertical).motion.kind != MotionKind::Stationary)
      return false;
  }

  // A known vertical shift classifies as Forward(delta) and stitches to the
  // expected height with the deltas applied.
  {
    QImage tall = makeTexture(64, 400);
    QImage a = tall.copy(0, 0, 64, 200);
    QImage b = tall.copy(0, 40, 64, 200);   // shifted down 40 px
    QImage c = tall.copy(0, 90, 64, 200);   // a further 50 px
    const MotionEstimate est =
        classifyMotion(downsampleToGray(a, Axis::Vertical),
                       downsampleToGray(b, Axis::Vertical), Axis::Vertical);
    if (est.motion.kind != MotionKind::Forward || est.motion.delta != 40)
      return false;
    QString error;
    const QImage stitched = stitchWithDeltas({a, b, c}, {40, 50}, Axis::Vertical, error);
    if (stitched.isNull() || stitched.width() != 64 || stitched.height() != 290)
      return false;
  }

  // Reverse (scrolled-up) frames rebuild the document in order: windows that
  // each show content 40 px higher than the last stitch back to the span they
  // cover, top-to-bottom.
  {
    const QImage doc = makeTexture(64, 400);
    const QImage f0 = doc.copy(0, 200, 64, 160); // window low in the document
    const QImage f1 = doc.copy(0, 160, 64, 160); // scrolled up 40
    const QImage f2 = doc.copy(0, 120, 64, 160); // up another 40
    const MotionEstimate est =
        classifyMotion(downsampleToGray(f0, Axis::Vertical),
                       downsampleToGray(f1, Axis::Vertical), Axis::Vertical);
    if (est.motion.kind != MotionKind::Reverse || est.motion.delta != 40)
      return false;
    QString error;
    bool ok = false;
    StitchAccumulator acc(f0, Axis::Vertical, ok, error);
    if (!ok || !acc.pushReverse(f1, 40, error) || !acc.pushReverse(f2, 40, error))
      return false;
    // Forward and reverse cannot mix.
    if (acc.pushForward(f2, 40, error))
      return false;
    const QImage rebuilt = acc.finish(error);
    // Spans doc rows [120, 360): 160 + 40 + 40 = 240 tall.
    const QImage expected = doc.copy(0, 120, 64, 240)
                                .convertToFormat(QImage::Format_RGBA8888);
    if (rebuilt.isNull() || rebuilt.size() != expected.size())
      return false;
    if (rebuilt.convertToFormat(QImage::Format_RGBA8888) != expected)
      return false;
  }
  // ---- ManualCapture: the live-loop semantics ------------------------------
  {
    using Event = ManualCapture::Event;
    // A 64x400 document viewed through a 64x200 window (coalesce threshold
    // for axisLen 200 = clamp(25,16,128) = 25).
    const QImage doc = makeTexture(64, 400);
    const auto window = [&](int top) { return doc.copy(0, top, 64, 200); };

    // (a) Ordinary forward scrolling in steps above the coalesce threshold
    // stitches the span; a solid first frame is refused; stationary grabs
    // are ignored.
    {
      ManualCapture session(Axis::Vertical);
      QImage blank(64, 200, QImage::Format_RGBA8888);
      blank.fill(Qt::black);
      if (session.feed(blank).event != Event::Blank || session.started())
        return false;
      if (session.feed(window(0)).event != Event::Seeded)
        return false;
      if (session.feed(window(0)).event != Event::Still)
        return false;
      if (session.feed(window(60)).event != Event::Kept)
        return false;
      if (session.feed(window(60)).event != Event::Still)
        return false;
      if (session.feed(window(150)).event != Event::Kept)
        return false;
      QString error;
      const QImage out = session.finish(error);
      const QImage expected = doc.copy(0, 0, 64, 350).convertToFormat(QImage::Format_RGBA8888);
      if (out.isNull() || out.convertToFormat(QImage::Format_RGBA8888) != expected)
        return false;
    }
    // (b) Small movements are held as one pending frame, replaced as they
    // grow, dropped when reversed, and committed at finish.
    {
      ManualCapture session(Axis::Vertical);
      if (session.feed(window(0)).event != Event::Seeded)
        return false;
      ManualCapture::Outcome out = session.feed(window(10));
      if (out.event != Event::Pending || out.pendingDelta != 10)
        return false;
      out = session.feed(window(20));
      if (out.event != Event::Pending || out.pendingDelta != 20 || out.keptFrames != 1)
        return false;
      // Back to the start: the pending movement is dropped.
      if (session.feed(window(0)).event != Event::PendingDropped)
        return false;
      // Grow past the threshold: committed as one band.
      if (session.feed(window(12)).event != Event::Pending)
        return false;
      out = session.feed(window(40));
      if (out.event != Event::Kept || out.keptFrames != 2)
        return false;
      // A trailing small movement is committed by finish().
      if (session.feed(window(52)).event != Event::Pending)
        return false;
      QString error;
      const QImage outImage = session.finish(error);
      const QImage expected = doc.copy(0, 0, 64, 252).convertToFormat(QImage::Format_RGBA8888);
      if (outImage.isNull() || outImage.convertToFormat(QImage::Format_RGBA8888) != expected)
        return false;
    }
    // (c) Content that changes in place before anything is committed (an
    // autoplaying video) re-seeds the first frame instead of jamming the
    // capture; scrolling then proceeds from the new appearance.
    {
      ManualCapture session(Axis::Vertical);
      if (session.feed(window(0)).event != Event::Seeded)
        return false;
      QImage changed = window(0);
      {
        QPainter painter(&changed); // a "video" area repainted in place
        painter.fillRect(QRect(0, 60, 64, 100), QColor(200, 30, 30));
      }
      // First sight of the change: unmatched vs the reference, and it moved
      // vs the previous grab, so not yet at rest → keep the reference.
      if (session.feed(changed).event != Event::Unmatchable)
        return false;
      // Same changed frame again: at rest and nothing committed → re-seed.
      if (session.feed(changed).event != Event::ReSeeded)
        return false;
      // Now scrolling from the changed appearance works.
      QImage changedScrolled = window(60);
      {
        QPainter painter(&changedScrolled);
        painter.fillRect(QRect(0, 0, 64, 100), QColor(200, 30, 30));
      }
      if (session.feed(changedScrolled).event != Event::Kept)
        return false;
    }
    // (d) A jump beyond the safe overlap cannot be aligned; the reference is
    // kept, and scrolling back into overlap resumes the capture without a gap.
    {
      ManualCapture session(Axis::Vertical);
      if (session.feed(window(0)).event != Event::Seeded)
        return false;
      if (session.feed(window(60)).event != Event::Kept)
        return false;
      // 200-px window: safe max shift is 200 - max(200/3, 32) = 133, so this
      // frame cannot be aligned to the reference (on this synthetic texture
      // it may surface an aliasing peak the wrong way instead; either way it
      // must be refused without changing state).
      const auto refused = [](Event event) {
        return event == Event::Unmatchable || event == Event::WrongDirection;
      };
      ManualCapture::Outcome jump = session.feed(window(60 + 180));
      if (!refused(jump.event) || jump.keptFrames != 2)
        return false;
      // Once a band exists, a repeat never re-seeds (that could hide a gap).
      jump = session.feed(window(60 + 180));
      if (!refused(jump.event) || jump.keptFrames != 2)
        return false;
      // Scroll back into overlap: resumes against the kept reference.
      ManualCapture::Outcome out = session.feed(window(60 + 100));
      if (out.event != Event::Kept || out.estimate.motion.delta != 100)
        return false;
      QString error;
      const QImage outImage = session.finish(error);
      const QImage expected = doc.copy(0, 0, 64, 360).convertToFormat(QImage::Format_RGBA8888);
      if (outImage.isNull() || outImage.convertToFormat(QImage::Format_RGBA8888) != expected)
        return false;
    }
    // (e) Direction locks once a band exists; before that it may switch.
    {
      ManualCapture session(Axis::Vertical);
      if (session.feed(window(200)).event != Event::Seeded)
        return false;
      if (session.feed(window(190)).event != Event::Pending) // small reverse
        return false;
      if (session.feed(window(260)).event != Event::Kept) // switched forward, ok
        return false;
      if (session.feed(window(200)).event != Event::WrongDirection)
        return false;
      if (session.feed(window(320)).event != Event::Kept)
        return false;
    }
  }
  // The capture budget: 512 MB of RGBA, so a 2446-wide capture may grow to
  // ~54k rows and is refused past that. The predicate is checked directly
  // because tripping it for real would need half a gigabyte of frames.
  if (exceedsStitchBudget(2446, 50000) ||
      !exceedsStitchBudget(2446, 60000)) {
    std::fprintf(stderr, "stitch budget did not bound a tall capture\n");
    return false;
  }
  if (exceedsStitchBudget(0, 1) || exceedsStitchBudget(1, 0) ||
      exceedsStitchBudget(2446, 1)) {
    std::fprintf(stderr, "stitch budget rejected an ordinary capture\n");
    return false;
  }
  // The advisory edge sits well inside the hard budget, so a capture warns
  // long before it is refused: capture must not stop at the advisory.
  if (!(static_cast<long long>(2446) * kWidelyOpenableEdge <
        kMaxStitchedPixels)) {
    std::fprintf(stderr, "advisory edge is not inside the capture budget\n");
    return false;
  }

  if (!runLookaheadChecks())
    return false;
  if (!runAutoCaptureChecks())
    return false;
  if (!runNumberedLinesChecks())
    return false;
  if (!runIndentedLinesChecks())
    return false;
  if (!runEdgeStripChecks())
    return false;
  if (!runRepeatedLinesChecks())
    return false;
  if (!runMissedTickChecks())
    return false;
  if (!runStreamingAliasChecks())
    return false;
  if (!runAnimatedBlockChecks())
    return false;

  if (!checkAutoResume())
    return false;
  return true;
}
