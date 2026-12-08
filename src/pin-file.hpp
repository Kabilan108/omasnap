/** @fileoverview Owns locks for pinned snapshot files and layout slots. */
#pragma once

#include <QString>
#include <memory>

struct OperationLog;
/** Tracks a pinned snapshot while its window is open. */
class PinSnapshotFile {
public:
  explicit PinSnapshotFile(QString path);
  ~PinSnapshotFile();

  PinSnapshotFile(const PinSnapshotFile &) = delete;
  PinSnapshotFile &operator=(const PinSnapshotFile &) = delete;

  [[nodiscard]] bool isLocked() const;
  [[nodiscard]] QString path() const { return path_; }
  [[nodiscard]] QString previewPath() const { return path_ + QStringLiteral(".preview.png"); }
  [[nodiscard]] static QString thumbnailPath(const QString &path) {
    return path + QStringLiteral(".thumb.png");
  }
  [[nodiscard]] QString dragDirectory() const { return path_ + QStringLiteral(".drag"); }
  [[nodiscard]] static bool isOwnedPath(const QString &path);
  /** Offers the edited preview under `fileName` in this document's private
   *  drag directory, without re-encoding it. Call on a worker. */
  [[nodiscard]] QString publishDragFile(const QString &fileName) const;
  void preserveForEditor();
  /** Retires the originating preview after its saved replacement is ready.
   *  Call on the output worker, before publishing completion. */
  void finishSavedPreview(const OperationLog &log, const QString &savedPath);

private:
  QString path_;
  int fd_ = -1;
  bool preserve_ = false;
};

/** Holds the first free layout slot on one output while a pin is active.
 *  An empty output name uses a slot column shared by all unnamed outputs. */
class PinSlotLock {
public:
  explicit PinSlotLock(const QString &output);
  ~PinSlotLock();

  PinSlotLock(const PinSlotLock &) = delete;
  PinSlotLock &operator=(const PinSlotLock &) = delete;

  [[nodiscard]] bool isLocked() const;
  [[nodiscard]] int index() const;
  [[nodiscard]] static QString fileName(const QString &output, int index);

private:
  int fd_ = -1;
  int index_ = -1;
};

/** Private, editable copy of a pin. Call on a worker; user files stay untouched. */
[[nodiscard]] std::shared_ptr<PinSnapshotFile>
copyPinDocument(const QString &path, QString &error);
