#pragma once

#include <memory>
#include <vector>

namespace sputnik::runtime {

// Synchronous callbacks may re-enter a map mutator on this thread. Borrow the
// ordered entries until the first write, then isolate all readers of that
// version with a single copy. Frozen maps shared by readers on different
// threads require no shared bookkeeping.
template <class Entry> class MapEntrySnapshot {
  using Entries = std::vector<Entry>;

public:
  explicit MapEntrySnapshot(const Entries &entries)
      : live_(entries), previous_(active_) {
    active_ = this;
  }

  MapEntrySnapshot(const MapEntrySnapshot &) = delete;
  MapEntrySnapshot &operator=(const MapEntrySnapshot &) = delete;

  ~MapEntrySnapshot() { active_ = previous_; }

  const Entries &entries() const { return saved_ ? *saved_ : live_; }

  static void before_write(const Entries &entries) {
    std::shared_ptr<const Entries> saved;
    for (auto *reader = active_; reader; reader = reader->previous_) {
      if (&reader->live_ != &entries || reader->saved_)
        continue;
      if (!saved)
        saved = std::make_shared<const Entries>(entries);
      reader->saved_ = saved;
    }
  }

private:
  inline static thread_local MapEntrySnapshot *active_ = nullptr;
  const Entries &live_;
  MapEntrySnapshot *const previous_;
  std::shared_ptr<const Entries> saved_;
};

} // namespace sputnik::runtime
