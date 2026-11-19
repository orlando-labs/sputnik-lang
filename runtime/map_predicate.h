#pragma once

#include <optional>
#include <string_view>

namespace sputnik::runtime {

enum class MapPredicate { Any, All, AnyKey, AllKeys, AnyValue, AllValues };
enum class MapPredicateInput { Pair, Key, Value };

constexpr std::optional<MapPredicate>
map_predicate_for(std::string_view selector) {
  if (selector == "any?") return MapPredicate::Any;
  if (selector == "all?") return MapPredicate::All;
  if (selector == "any_key?") return MapPredicate::AnyKey;
  if (selector == "all_keys?") return MapPredicate::AllKeys;
  if (selector == "any_value?") return MapPredicate::AnyValue;
  if (selector == "all_values?") return MapPredicate::AllValues;
  return std::nullopt;
}

constexpr bool map_predicate_requires_all(MapPredicate predicate) {
  return predicate == MapPredicate::All ||
         predicate == MapPredicate::AllKeys ||
         predicate == MapPredicate::AllValues;
}

constexpr MapPredicateInput map_predicate_input(MapPredicate predicate) {
  switch (predicate) {
  case MapPredicate::AnyKey:
  case MapPredicate::AllKeys:
    return MapPredicateInput::Key;
  case MapPredicate::AnyValue:
  case MapPredicate::AllValues:
    return MapPredicateInput::Value;
  case MapPredicate::Any:
  case MapPredicate::All:
    return MapPredicateInput::Pair;
  }
  return MapPredicateInput::Pair;
}

} // namespace sputnik::runtime
