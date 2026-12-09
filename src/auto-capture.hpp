/** @fileoverview Automatic scroll capture: the pure decision loop that pairs
 *  the injection worker's scroll ticks with captured frames, plus the
 *  lock-step handshake between them. No compositor dependency, so every
 *  decision runs in the offscreen smoke harness. */
#pragma once

#include "stitch.hpp"

#include <QImage>
#include <QString>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

namespace stitch {

/// Consecutive stationary observations that confirm the end of content (a
/// single one may be a delayed paint or a swallowed wheel event).
inline constexpr int kAutoEndConfirmationProbes = 2;
/// Wheel notches per normal automatic scroll tick, its dynamic upper bound,
/// and the single-notch alignment probe.
inline constexpr int kNotchesPerTick = 3;
inline constexpr int kMaxNotchesPerTick = 12;
inline constexpr int kProbeNotches = 1;
/// Largest fraction of the region one automatic step may travel. A tick the
/// page misses (a late paint, a swallowed wheel event) lands on top of the
/// next one, so two steps (0.60 of the region) must stay within the matcher's
/// reach (two thirds of the region). That margin is all there is, and the fit
/// does not cover two cases:
/// - Unchanged edges. The matcher leaves out what does not move, so a sticky
///   header or footer shrinks its reach to two thirds of the moving part. Past
///   about a tenth of the region, a doubled step is out of reach.
/// - Short regions. A region shorter than one notch's travel divided by this
///   fraction still takes one notch, which already travels more than this
///   fraction; doubled, it can be out of reach.
/// In both cases the doubled step is left to the cadence check in streaming
/// and to the lookahead, which stop the capture rather than commit an alias.
inline constexpr double kMaxStepFraction = 0.30;
static_assert(2 * kMaxStepFraction < 1.0 - 1.0 / kMinOverlapDen);
/// Notches per normal tick once one notch is known to move `perNotch` px
/// across a region `extent` px long: as many as keep a step within
/// kMaxStepFraction of the region, and at least one.
[[nodiscard]] int fittedNotchesPerTick(int extent, double perNotch);

/// Short history of fully verified normal auto-scroll steps. At a confirmed
/// endpoint the final partial movement cannot exceed a stable full step,
/// which rejects distant visual aliases in repeated content; unstable samples
/// deliberately yield no bound, preserving the explicit pause over a guess.
class AutoStepCalibration {
public:
  void recordVerifiedNormalStep(int delta);
  [[nodiscard]] std::optional<int> endpointUpperBound() const;

private:
  std::vector<int> recent_;
};

/// The lock-step handshake between the injection worker and the capture loop.
/// The worker publishes a monotonically increasing ready cycle (cycle 1 is
/// the unscrolled first frame) and blocks until that exact cycle is
/// acknowledged with the notch count for the NEXT scroll; the first
/// acknowledgment of a cycle wins and each is consumed exactly once. There
/// is deliberately no timeout: a slow grab blocks scrolling instead of racing
/// past unrecorded content.
class CaptureHandshake {
public:
  [[nodiscard]] std::uint64_t readyCycle() const {
    return readyCycle_.load(std::memory_order_acquire);
  }
  /// Worker side: announce the next settled frame; returns its cycle.
  std::uint64_t publishReady() {
    return readyCycle_.fetch_add(1, std::memory_order_acq_rel) + 1;
  }
  void acknowledge(std::uint64_t cycle) {
    acknowledgeWithNotches(cycle, kNotchesPerTick);
  }
  void acknowledgeWithNotches(std::uint64_t cycle, int notches);
  /// Worker side: wait until `cycle` is acknowledged; empty when stopped.
  [[nodiscard]] std::optional<int>
  waitForCapture(std::uint64_t cycle, const std::atomic<bool> &stop);

private:
  std::atomic<std::uint64_t> readyCycle_{0};
  mutable std::mutex mutex_;
  std::uint64_t ackCycle_ = 0;
  int ackNotches_ = kNotchesPerTick;
  bool ackConsumed_ = true;
};

/// What one lookahead resolution means for the automatic scroller.
struct AutoProbeDecision {
  enum class Kind { Commit, ProbeAgain, End, Pause };
  enum class PauseReason { StillAmbiguous, Stationary };
  Kind kind = Kind::ProbeAgain;
  ForwardMatchPath path;                          // Commit
  bool periodic = false;                          // Commit via known-forward
  std::optional<ForwardMatchCandidate> endCandidate; // End
  PauseReason pauseReason = PauseReason::StillAmbiguous; // Pause
  std::optional<ForwardMatchPath> bestEffort;     // Pause
};
[[nodiscard]] AutoProbeDecision
autoProbeDecision(const ForwardLookaheadResolution &resolution,
                  int priorStationaryProbes,
                  std::optional<ForwardMatchCandidate> calibratedEnd);

/// The automatic capture session: feed the cropped frame of each consumed
/// ready cycle; the outcome says what happened and how to acknowledge the
/// cycle. Frames are committed only once verified: an ambiguous pair is held
/// while a one-notch probe resolves it against a third frame.
class AutoCapture {
public:
  /// How the overlay must acknowledge the consumed cycle.
  enum class Ack {
    Normal, ///< acknowledge(cycle): next scroll is a full tick
    Probe,  ///< acknowledgeWithNotches(cycle, 1): a one-notch probe follows
    Hold,   ///< do not acknowledge: the worker stays parked on this cycle
  };
  enum class Event {
    Blank,            ///< solid first frame refused (copy raced the overlay)
    Seeded,           ///< first frame accepted
    Appended,         ///< a verified forward step was committed
    StillOnce,        ///< first stationary cycle (delayed paint?), retry
    ReachedEnd,       ///< second stationary cycle: content cannot advance
    ProbeStarted,     ///< ambiguous pair held; probing with one notch
    ProbeAgain,       ///< first stationary probe; probing once more
    Committed,        ///< probe resolved or kept anyway: held frames committed
    ReachedEndAtSeam, ///< end confirmed at an ambiguous seam; F1 committed
    Paused,           ///< cannot verify; held frames kept for an explicit choice
    Halted,           ///< unrecoverable; capture keeps only committed frames
  };
  enum class HaltReason {
    None,
    LostAlignment,
    MovedBackward,
    Unmatchable,
    BlankFrames,
    AppendFailed,
    ReachedLimit, ///< the capture hit its size budget; finish it
  };
  struct Outcome {
    Event event = Event::StillOnce;
    Ack ack = Ack::Normal;
    MotionEstimate estimate;
    int firstDelta = 0;  ///< Committed / ReachedEndAtSeam
    int secondDelta = 0; ///< Committed (0 when one frame was held)
    HaltReason haltReason = HaltReason::None;
    AutoProbeDecision::PauseReason pauseReason =
        AutoProbeDecision::PauseReason::StillAmbiguous;
    bool hasBestEffort = false; ///< Paused: continueAnyway() is available
    QString error;
  };

  explicit AutoCapture(Axis axis);
  /// Sets the wheel-notch count of a normal tick, the one each Ack::Normal
  /// scrolls, so cadence tie-breaking, step calibration and the notch count
  /// resumeFromEnd() reports follow dynamic notch fitting. Set it before the
  /// first frame too when the first tick is not kNotchesPerTick.
  void setNotchesPerTick(int notches);
  /// A streaming step that matches only poorly (error above
  /// kMaxAmbiguousError) is committed only when it is as long as the ticks
  /// since the last committed frame made it: each as long as the last closely
  /// matched one-tick step at this notch count. Anything else, including any
  /// such step before one tick has been measured, pauses with the step as the
  /// best effort.
  [[nodiscard]] Outcome feed(const QImage &cropped);
  /// Commit the paused best-effort path (an unverified seam the user chose to
  /// keep); counts toward unverifiedSeams().
  [[nodiscard]] Outcome continueAnyway();
  /// Drop the held frames and end the capture with only verified content.
  void abandonPause();
  /// Takes a finished session back to streaming, keeping every band it has.
  /// The end of a page and a capture that simply stopped scrolling look the
  /// same from here, both being a still screen, so resuming is the caller's
  /// call, and a page that really had ended just concludes again.
  /// Returns how many wheel notches the page has moved past the last committed
  /// frame: a pause leaves it a tick and a probe ahead, or two ticks and a
  /// probe after a missed tick. Scroll them back before the next frame so it
  /// is compared from where the committed one was taken. Notches no frame has
  /// shown moving (stationary probes, a page that ended) are not counted.
  [[nodiscard]] int resumeFromEnd();
  [[nodiscard]] QImage finish(QString &error);
  [[nodiscard]] bool started() const { return accumulator_.has_value(); }
  [[nodiscard]] bool reachedEnd() const { return state_ == State::EndReached; }
  [[nodiscard]] bool halted() const { return state_ == State::Halted; }
  [[nodiscard]] int keptFrames() const { return kept_; }
  /// Whether the capture is already longer than most other software will
  /// open. Advisory: capture continues and the result edits normally.
  [[nodiscard]] bool exceedsWidelyOpenableEdge() const {
    return accumulator_ && accumulator_->exceedsWidelyOpenableEdge();
  }
  [[nodiscard]] int unverifiedSeams() const { return unverifiedSeams_; }

private:
  enum class State { Streaming, Probing, Paused, EndReached, Halted };
  Outcome outcome(Event event, Ack ack) const;
  [[nodiscard]] Outcome consume(const QImage &input);
  /// Counts the wheel input the last outcome's acknowledgment scrolled. It is
  /// counted when the next frame arrives, at the notch count the caller
  /// scrolled it with: the fit can change that count after an outcome.
  void countAcknowledged();
  /// The page shows the last committed frame: a frame was just committed, or
  /// the caller scrolls back to it. No wheel input is outstanding.
  void clearWheelInput();
  /// The fed frame moved: the wheel input so far has reached the page.
  void markMoved();
  [[nodiscard]] bool matchesWheelCadence(int delta) const;

  Axis axis_;
  State state_ = State::Streaming;
  std::optional<StitchAccumulator> accumulator_;
  GrayView lastGray_; // last committed frame
  std::optional<ForwardLookahead> lookahead_;
  QImage heldF1_;
  GrayView heldF1Gray_;
  QImage heldF2_;
  GrayView heldF2Gray_;
  int stationaryProbes_ = 0;
  std::optional<ForwardMatchPath> pausedBestEffort_;
  AutoProbeDecision::PauseReason pausedReason_ =
      AutoProbeDecision::PauseReason::StillAmbiguous;
  AutoStepCalibration calibration_;
  int notchesPerTick_ = kNotchesPerTick;
  /// How far one normal tick at notchesPerTick_ moved the page, from the last
  /// closely matched step that followed exactly one tick.
  std::optional<int> verifiedTick_;
  /// Wheel input acknowledged since the last committed frame: normal ticks,
  /// notches a later frame showed reaching the page, and notches no frame has
  /// shown moving anything yet.
  int ticksSinceCommit_ = 0;
  int notchesMoved_ = 0;
  int notchesUnseen_ = 0;
  Ack pendingAck_ = Ack::Hold;
  int blankFirstFrames_ = 0;
  int consecutiveNoScroll_ = 0;
  int kept_ = 0;
  int unverifiedSeams_ = 0;
  HaltReason haltReason_ = HaltReason::None;
};

} // namespace stitch
