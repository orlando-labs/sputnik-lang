found = ((0..).lazy.select |x|: x % 2 == 0).find_with_index.with_index |x, i|: i == 3
if found != (6, 3): raise ValueError("lazy indexed search regression")
print "PASS lazy indexed search"
seen = []
for x with_index i in (0.0..1.0:0.5):
  seen.push!((x, i))
if seen != [(0.0, 0), (0.5, 1), (1.0, 2)]:
  raise ValueError("float range iteration regression")

def check(value): raise ValueError("effect unwind regression") unless value

result = catch(:done):
  [1, 2].for_each |x|:
    throw :done, x + 40
check(result == 41)
result = catch(:outer):
  catch(:other):
    throw :outer, 42
check(result == 42)
finalized = []
found = catch(:replace_break):
  for x in [1]:
    try:
      try:
        break
      ensure:
        throw :replace_break, 44
    ensure:
      finalized.push!(45)
check(found == 44 and finalized == [45])

# The same block switches between unboxed and dynamic sends across yields.
check(([3, "xy", 5].map |x|: x + x) == [6, "xyxy", 10])
total = 0
failed = try:
  [1, 2, 9223372036854775807].for_each |x|: total += x
  false
rescue OverflowError:
  true
check(failed and total == 3)
holder = ["previous"]
3.times |i|:
  holder = i
check(holder == 2)

# A bare callable parameter must still invoke its closure exactly once.
class EchoArg:
  def echo(x): x
echoer = EchoArg()
calls = 0
thunk = ||:
  calls += 1
  12
check(([3, (&thunk), 5].map |x|: echoer.echo(x)) == [3, 12, 5])
check(calls == 1)
def forwarded_values(items, initial):
  items.reduce((&initial)) |x, op|: op.echo(x)
check(forwarded_values([echoer, echoer], 0) == 0)
check(forwarded_values([echoer, echoer], (&thunk)) == 12)
check(calls == 2)

sum = 0
[2, 7].each_with_index |x, i|: sum += x * i
check(sum == 7)

def indexed_return(items):
  for x with_index i in items:
    if i == 1: return x
  -1
check(indexed_return([10, 20, 30]) == 20)
def pack_values(*items): items
packs = [5, 9].map.with_index(&pack_values)
check(packs == [(5, 0), (9, 1)])
saved = []
for x with_index i in [10, 20, 30]:
  cb = ||: x + i
  saved.push!((&cb))
check((saved.map |cb|: cb()) == [10, 21, 32])
