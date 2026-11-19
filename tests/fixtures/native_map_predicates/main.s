package native.map_predicates

export main

def main():
  if {}.any_key? or {}.any_value? or not {}.all_keys? or not {}.all_values?:
    return 0
  if {a: false}.any_value? or {a: null}.all_values? or not {a: true}.all_keys?:
    return 0

  strict = StrictMap{a: false, "a": true, b: null}
  keys = []
  found = strict.any_key? |key|:
    keys.push!(key)
    key == "a"
  return 0 unless found and keys == [:a, "a"]
  all_keys = strict.all_keys? |key|: key == :a
  any_value = strict.any_value? |value|: value
  return 0 if all_keys or not any_value

  entries = HashMap{a: 1, b: 2, c: 3}
  seen = []
  all = entries.all_values? |value|:
    seen.push!(value)
    entries[:b] = 42 if value == 1
    value < 3
  return 0 unless not all and seen == [1, 2, 3] and entries[:b] == 42

  if {}.any? or not {}.all?:
    return 0
  if {a: null, b: false}.any? or not {a: 0, b: true}.all?:
    return 0

  seen = []
  any = Map{a: false, b: true, c: true}.any? |key, value|:
    seen.push!(key)
    value
  return 0 unless any and seen == [:a, :b]

  seen = []
  all = HashMap{a: true, b: false, c: true}.all? |key, value|:
    seen.push!(key)
    value
  return 0 if all or seen != [:a, :b]

  strict = StrictMap{a: false, "a": true}
  quoted_key = strict.any? |key, value|: key == "a" and value
  return 0 unless quoted_key and not strict.all?

  changed = StrictHashMap{a: 1, b: 2}
  nested_matched = false
  values = []
  complete = changed.all? |key, value|:
    if key == :a:
      changed[:b] = 7
      nested_matched = changed.any? |inner_key, inner_value|:
        if inner_key == :a:
          changed.shift!
          changed[:b] = 9
          changed[:c] = 3
        inner_value == 7
    values.push!(value)
    true
  if complete and nested_matched and values == [1, 2] and changed[:b] == 9 and changed[:c] == 3:
    return 42
  0
