#ifndef SPUTNIK_RANGE_SLICE_H
#define SPUTNIK_RANGE_SLICE_H

#include <cstdint>
#include <optional>

namespace sputnik::runtime {

struct RangeSlice {
  std::int64_t start;
  std::int64_t stop;
  std::int64_t step;

  bool includes(std::int64_t index) const {
    return step > 0 ? index < stop : index > stop;
  }
};

// Sputnik slices validate both ends instead of clamping them. The resulting
// stop is exclusive in either direction and may be size or -1.
inline std::optional<RangeSlice>
normalize_range_slice(std::optional<std::int64_t> start,
                      std::optional<std::int64_t> finish, std::int64_t step,
                      bool inclusive, std::int64_t size) {
  if (!start || step == 0 || size <= 0) return std::nullopt;
  const auto normalize = [size](std::int64_t index) {
    return index < 0 ? size + index : index;
  };
  const auto first = normalize(*start);
  if (first < 0 || first >= size) return std::nullopt;
  if (!finish) return RangeSlice{first, step > 0 ? size : -1, step};
  const auto last = normalize(*finish);
  if (last == size && step > 0 && !inclusive) {
    return RangeSlice{first, size, step};
  }
  if (last < 0 || last >= size) return std::nullopt;
  const auto stop = inclusive ? last + (step > 0 ? 1 : -1) : last;
  return RangeSlice{first, stop, step};
}

} // namespace sputnik::runtime

#endif
