export main

def check(value): raise ValueError("null coalescing regression") unless value

class NotNull:
  def ==(other): true
  def null?(): true

def main():
  check((null ?? 42) == 42)
  check((false ?? 42) == false)
  check((false or 42) == 42)
  check((null or 42) == 42)
  check((0 ?? 42) == 0 and (0 or 42) == 0)
  check(("" ?? 42) == "" and ("" or 42) == "")
  check(([] ?? 42) == [] and ([] or 42) == [])
  check(({} ?? 42) == {} and ({} or 42) == {})
  object = NotNull()
  check(NotNull === (object ?? 42))
  calls = []
  left = |value|:
    calls.push!(:left)
    value
  fallback = ||:
    calls.push!(:right)
    42
  check((left(false) ?? fallback()) == false)
  check(calls == [:left])
  calls.clear!()
  check((left(null) ?? fallback()) == 42)
  check(calls == [:left, :right])
  check((1 ?? (1 // 0)) == 1)
  check((null ?? null ?? false ?? 42) == false)
  check((false ?? true or 42) == false)
  check((false or null ?? 42) == 42)
  check((null ?? true and false) == false)
  check((null ?? 1 + 2 * 3) == 7)
  check((null ?? -2 ** 2) == -4)
  check((null ?? not 1 == 2) == true)
  compact = null
  check((compact??42) == 42)
  ready? = false
  check((ready? ?? 42) == false)
  ready??=true
  check(ready? == false)
  continued = null
    ?? null
    ?? 42
  check(continued == 42)
  missing = {}
  check((missing[?:key] ?? 42) == 42)
  check((null.?.value ?? 42) == 42)
  check((|x|: x ?? 42)(null) == 42)
  mapped = [null, false].map: $it??42
  check(mapped == [42, false])
  73
  kept = [(false ?? $_), $_]
  check(kept == [false, 73])
  74
  defaulted = [(null ?? $_), $_]
  check(defaulted == [74, 74])
  true

check(main())
print("PASS null coalescing VM/native")
