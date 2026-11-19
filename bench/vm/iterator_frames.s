# Collection construction and checksum validation are outside the timed loop.
# The indexed sum includes both the item and its ordinal.
def measure(label, expected, &body):
  warm = body()
  raise ValueError("warmup checksum for #{label}") unless warm == expected
  started = Time.monotonic
  result = body()
  elapsed = (Time.monotonic - started).total_nanoseconds
  raise ValueError("checksum for #{label}") unless result == expected
  print "ITERATOR #{label} #{elapsed} #{result}"

def sum_times(n):
  total = 0
  n.times |i|: total += i
  total

def sum_for_each(items):
  total = 0
  items.for_each |item|: total += item
  total

def sum_indexed(items):
  total = 0
  for item with_index i in items:
    total += item + i
  total

def sum_each(items):
  total = 0
  items.each |item|: total += item
  total

def sum_while(n):
  total = 0
  i = 0
  while i < n:
    total += i
    i += 1
  total

def run():
  n = 200000
  items = Array.of(n) |i|: i
  expected = 19999900000
  measure("times", expected): sum_times(n)
  measure("for_each", expected): sum_for_each(items)
  measure("for_with_index", 2 * expected): sum_indexed(items)
  measure("each", expected): sum_each(items)
  measure("reduce", expected):
    items.reduce(0) |total, item|: total + item
  measure("while", expected): sum_while(n)

run()
