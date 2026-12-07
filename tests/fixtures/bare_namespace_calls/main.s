package bare_namespace_calls

import "./provider" as provider
from "./provider" import answer

def through_parameter(provider): provider.answer
def through_parameter_chain(provider): provider.answer.to_str
def through_parameter_call(provider): provider.answer()
def through_parameter_reference(provider):
  shadow_reference = &provider.answer
  shadow_reference()

raise ValueError("namespace bare call") unless provider.answer == 42
reference = &provider.answer
imported = &answer
raise ValueError("reference construction invoked") unless provider.call_count == 1
raise ValueError("namespace reference") unless reference() == 42
raise ValueError("import remains a value") unless imported() == 42
raise ValueError("reference export identity") unless (&reference) == (&imported)
defaults_reference = &provider.defaults
raise ValueError("reference keyword forwarding") unless defaults_reference(40, offset: 2) == 42
block_reference = &provider.invoke
raise ValueError("reference block forwarding") unless (block_reference: 42) == 42
returned = provider.factory
raise ValueError("callable result invoked twice") unless provider.call_count == 3
raise ValueError("callable result") unless returned() == 42
raise ValueError("dot-call of result") unless provider.factory.() == 42
raise ValueError("chained bare result") unless provider.answer.to_str == "42"
raise ValueError("safe namespace bare call") unless provider.?.answer == 42
raise ValueError("exactly once per read") unless provider.call_count == 7
raise ValueError("default argument binding") unless provider.defaults == 42
raise ValueError("rest and optional block") unless provider.rest == 42
raise ValueError("explicit namespace call") unless provider.defaults(40, offset: 2) == 42
with_block = provider.invoke: 42
raise ValueError("namespace block call") unless with_block == 42
box_class = provider.Box
box = box_class()
raise ValueError("class export read") unless box.answer == 9
raise ValueError("chained namespace class") unless provider.Box.build.answer == 9
raise ValueError("implicit self bare call") unless box.through_self == 9
raise ValueError("lexical namespace shadow") unless through_parameter(box) == 9
raise ValueError("chained namespace shadow") unless through_parameter_chain(box) == "9"
raise ValueError("explicit namespace shadow") unless through_parameter_call(box) == 9
raise ValueError("namespace reference shadow") unless through_parameter_reference(box) == 9
rejected = false
try:
  provider.required
rescue ArgumentError:
  rejected = true
raise ValueError("required argument accepted") unless rejected

local_calls = []
def local_answer():
  local_calls.push!(1)
  42

def through_callback(callback): callback
def through_capture(callback):
  invoke = ||: callback
  invoke

def with_defaults(value = 41, offset: 1): value + offset
def with_rest(*values, **keywords, &block): values.count + keywords.count + (if &block == null then 42 else block())
def invoke_block(&block): block
def forward_block(&block): invoke_block(&block)
def required(value): value
def through_rebound_capture():
  value = 1
  1.times:
    value = &local_answer
  value

callback = &local_answer
copy = &callback
raise ValueError("reference read invoked") unless local_calls.count == 0
raise ValueError("free bare call") unless local_answer == 42
raise ValueError("callback bare call") unless callback == 42
raise ValueError("copied reference call") unless copy() == 42
raise ValueError("parameter bare call") unless through_callback((&callback)) == 42
raise ValueError("capture bare call") unless through_capture((&callback)) == 42
raise ValueError("explicit call double invoked") unless local_answer() == 42
raise ValueError("dot-call double invoked") unless local_answer.() == 42
raise ValueError("grouped call double invoked") unless (local_answer)() == 42
raise ValueError("function reads execute once") unless local_calls.count == 8
raise ValueError("captured rebinding lost bare call") unless through_rebound_capture() == 42
raise ValueError("free defaults") unless with_defaults == 42
raise ValueError("free rest") unless with_rest == 42
forwarded = forward_block: 42
raise ValueError("block forwarding") unless forwarded == 42
raise ValueError("imported bare function") unless answer == 42
rejected = false
try:
  required
rescue ArgumentError:
  rejected = true
raise ValueError("bare required function accepted") unless rejected
# Exercise the same call site with integers, a closure, and strings.
def add_values(lhs, rhs): lhs + rhs
def element(items, index): items[index]
def sum_heads(rows):
  i = 0
  total = 0
  while i < rows.count():
    head = element(rows[i], 0)
    total = add_values(total, head)
    i = i + 1
  total

raise ValueError("numeric call chain") unless sum_heads([[2], [5]]) == 7
calls_before = local_calls.count()
raise ValueError("callable list item") unless sum_heads([[2], [(&local_answer)]]) == 44
raise ValueError("callable ran twice") unless local_calls.count() == calls_before + 1
raise ValueError("dynamic addition") unless add_values("A", "B") == "AB"
raise ValueError("negative index") unless element([3, 9], -1) == 9
rejected = false
try:
  sum_heads([[2], []])
rescue IndexError:
  rejected = true
raise ValueError("missing list item") unless rejected
rejected = false
try:
  add_values(9223372036854775807, 1)
rescue OverflowError:
  rejected = true
raise ValueError("overflow in specialized call") unless rejected

# A captured function can be replaced between two calls at the same site.
def transform(value): value + 1
def apply_step(value): transform(value) + 1
def double_value(value): value * 2
raise ValueError("initial lexical callee") unless apply_step(6) == 8
transform = &double_value
raise ValueError("rebound lexical callee") unless apply_step(6) == 13
print "PASS bare namespace calls, references, defaults, blocks, classes and shadowing"
