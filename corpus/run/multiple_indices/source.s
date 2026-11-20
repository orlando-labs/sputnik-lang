package conformance.run

class IndexPair:
  attr stored

  def index_many(keys, optional): (keys, optional)

  def set_indices!(keys, value):
    @stored = (keys, value)
    null

def check(ok, message):
  raise ValueError(message) unless ok

def record(log, value):
  log.push!(value)
  value

export main

def main(): print(probe())

def probe():
  xs = [1, 9, 2]
  check(xs[0, 2, ?6] == (1, 2, null), "mixed array indices")
  check(xs[?6, -1, 0..1, 2..0:-2, 0...3] == (null, 2, [1, 9], [2, 1], xs), "range and negative indices")
  check(xs[0,] == (1,), "single index with trailing comma")
  check((1, 9, 2)[1, 0] == (9, 1), "tuple receiver")
  m = {:a: 1, :b: 2, (:a, :b): 7}
  check(m[:a, :b, ?:c] == (1, 2, null), "mixed map indices")
  check(m[(:a, :b)] == 7 and m[(:a, :b), :a] == (7, 1), "tuple is still one key")
  strict = StrictMap{a: 1}
  check(strict[:a, ?"a"] == (1, null), "strict map matches exact keys")
  hashed = HashMap{a: 1, b: 2}
  strict_hashed = StrictHashMap{a: 1, "a": 2}
  check(hashed["a", :b, ?:c] == (1, 2, null) and strict_hashed[:a, "a"] == (1, 2),
        "hash maps use their normal key equivalence")
  log = []
  check(record(log, xs)[record(log, 0), record(log, 2)] == (1, 2) and log == [xs, 0, 2],
        "receiver and indices are evaluated once in order")
  absent = null
  check(absent.?.[record(log, 1), 0] == null and log == [xs, 0, 2], "safe receiver skips indices")

  errors = []
  try:
    xs[?6, 7]
  rescue IndexError:
    errors.push!(:index)
  try:
    m[?:c, :d]
  rescue KeyError:
    errors.push!(:key)
  check(errors == [:index, :key], "strict lookups raise their usual errors")

  custom = IndexPair()
  check(custom[1, ?2] == ((1, 2), (false, true)), "custom multi-index receiver")
  assigned = (custom[1, 2] = 9)
  check(assigned == 9 and custom.stored == ((1, 2), 9), "custom multi-index assignment")
  42
