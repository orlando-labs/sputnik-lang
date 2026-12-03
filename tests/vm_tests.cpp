#include "runtime/vm.h"

#include "bytecode/emitter.h"
#include "bytecode/format.h"
#include "frontend/ast/expr.h"
#include "frontend/binder/binder.h"
#include "frontend/hir/hir.h"
#include "frontend/lexer/lexer.h"
#include "frontend/parser/parser.h"
#include "package/package.h"
#include "runtime/macro_expander.h"
#include "runtime/stdlib_registry.h"
#include "runtime/vm_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "vm test failed: " << message << "\n";
    std::exit(1);
  }
}

template <typename Predicate>
bool wait_for_condition(Predicate predicate,
                        std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

std::size_t count_occurrences(const std::string &text,
                              const std::string &needle) {
  if (needle.empty()) {
    return 0;
  }
  std::size_t count = 0;
  std::size_t offset = 0;
  while ((offset = text.find(needle, offset)) != std::string::npos) {
    ++count;
    offset += needle.size();
  }
  return count;
}

sputnik::bytecode::EmitResult emit_ok(const std::string &source) {
  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }

  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseModuleResult parse_result = parser.parse_module_unit();
  if (!parse_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(parse_result.diagnostics);
    std::exit(1);
  }

  sputnik::binder::BindResult bind_result =
      sputnik::binder::bind_module(parse_result.items, parse_result.module_name);
  if (!bind_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(bind_result.diagnostics);
    std::exit(1);
  }

  sputnik::hir::Program program = sputnik::hir::lower_module(
      parse_result.items, parse_result.module_name, bind_result.graph);
  sputnik::bytecode::EmitResult emit_result =
      sputnik::bytecode::emit_program(program, parse_result.module_name);
  if (!emit_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(emit_result.diagnostics);
    std::exit(1);
  }
  return emit_result;
}

const sputnik::bytecode::BcMethod *
method_by_name(const sputnik::bytecode::BcModule &module,
               const std::string &name);
std::uint32_t symbol_id_or_die(const sputnik::bytecode::BcModule &module,
                               const std::string &name);
std::uint32_t append_integer_const(sputnik::bytecode::BcModule *module,
                                   std::int64_t value);
const sputnik::runtime::ExecutionLocal *
execution_local_by_name(const sputnik::runtime::ExecutionResult &result,
                        const std::string &name);
std::string
string_value_text_or_die(const sputnik::runtime::Value &value,
                         const sputnik::bytecode::BcModule &module,
                         const sputnik::runtime::ExecutionResult &result);
sputnik::runtime::ExecutionResult execute_emitted_init(const std::string &source);
void expect_integer_list(const sputnik::runtime::Value &value,
                         const std::vector<std::int64_t> &expected,
                         const std::string &message);

sputnik::runtime::RuntimeIoProviderStatus provider_ok() {
  sputnik::runtime::RuntimeIoProviderStatus status;
  status.handled = true;
  status.ok = true;
  return status;
}

class TestIoProvider final : public sputnik::runtime::RuntimeIoProvider {
public:
  std::unordered_map<std::string, std::string> files;

  sputnik::runtime::RuntimeIoProviderStatus
  fs_exists(const std::string &path) override {
    sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
    status.boolean = files.find(path) != files.end();
    return status;
  }

  sputnik::runtime::RuntimeIoProviderStatus
  fs_file(const std::string &path) override {
    return fs_exists(path);
  }

  sputnik::runtime::RuntimeIoProviderStatus
  fs_dir(const std::string &path) override {
    (void)path;
    sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
    status.boolean = false;
    return status;
  }

  sputnik::runtime::RuntimeIoProviderStatus
  fs_metadata(const std::string &path) override {
    auto found = files.find(path);
    if (found == files.end()) {
      sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
      status.ok = false;
      status.error_name = "FileNotFoundError";
      status.message = "provider file not found";
      return status;
    }
    sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
    status.size = found->second.size();
    status.file = true;
    return status;
  }

  sputnik::runtime::RuntimeIoProviderStatus
  fs_read_bytes(const std::string &path,
                std::optional<std::size_t> limit) override {
    auto found = files.find(path);
    if (found == files.end()) {
      sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
      status.ok = false;
      status.error_name = "FileNotFoundError";
      status.message = "provider file not found";
      return status;
    }
    if (limit.has_value() && found->second.size() > *limit) {
      sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
      status.ok = false;
      status.error_name = "ArgumentError";
      status.message = "read_bytes limit exceeded";
      return status;
    }
    sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
    status.bytes = found->second;
    status.count = status.bytes.size();
    return status;
  }

  sputnik::runtime::RuntimeIoProviderStatus
  fs_write_bytes(const std::string &path, const std::string &bytes, bool create,
                 bool truncate, bool append = false) override {
    (void)create;
    sputnik::runtime::RuntimeIoProviderStatus status = provider_ok();
    if (append && !truncate) {
      files[path] += bytes;
    } else {
      files[path] = bytes;
    }
    status.count = bytes.size();
    return status;
  }
};

void test_execute_emitted_method() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def echo(x):\n"
                                                          "  x\n");
  expect(emit_result.module.methods.size() == 1, "expected one method");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.methods[0].entry_code_id,
      {sputnik::runtime::Value::integer(7)});
  expect(exec.ok(), "echo execution failed");
  expect(exec.value.is_integer(), "echo should return integer");
  expect(exec.value.as_integer() == 7, "echo should return argument");
}

// Regression for bench/polyglot/repro/direct_method_capture_failure.s:
// executing a compiled top-level method directly by its entry_code_id must
// materialize the closure captures that module initialization would create.
// Before the fix this faulted with "VMError: capture slot out of range"
// because main()'s body captures the sibling helper() but direct entry never
// ran module init to bind it.
void test_direct_entry_materializes_sibling_captures() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def helper(value):\n"
                                                          "  value + 1\n"
                                                          "\n"
                                                          "def main():\n"
                                                          "  helper(41)\n"
                                                          "\n"
                                                          "main()\n");
  const sputnik::bytecode::BcMethod *main_method =
      method_by_name(emit_result.module, "main");
  expect(main_method != nullptr, "main method should exist");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, main_method->entry_code_id);
  expect(exec.ok(), "direct main entry should not fault on sibling captures");
  expect(exec.value.is_integer(), "direct main entry should return integer");
  expect(exec.value.as_integer() == 42,
         "direct main entry should return helper(41) == 42");
}

void test_execute_return_keyword() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "def early(x):\n"
      "  if x > 10:\n"
      "    return \"big\"\n"
      "  \"small\"\n"
      "\n"
      "def bare(x):\n"
      "  x * 2\n"
      "  return\n"
      "\n"
      "def from_loop(n):\n"
      "  i = 0\n"
      "  while i < 100:\n"
      "    if i == n:\n"
      "      return i * 10\n"
      "    i = i + 1\n"
      "  0 - 1\n"
      "\n"
      "a = early(20)\n"
      "b = early(3)\n"
      "c = bare(21)\n"
      "d = from_loop(4)\n"
      "if a == \"big\" and b == \"small\" and c == 42 and d == 40:\n"
      "  42\n"
      "else:\n"
      "  0\n");
  expect(exec.ok(), "return keyword probe should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "return keyword probe result");
}

void test_execute_return_runs_nested_ensure_inner_to_outer() {
  const sputnik::runtime::ExecutionResult exec =
      execute_emitted_init("cell = [\"\"]\n"
                           "\n"
                           "def record(t):\n"
                           "  cell[0] = cell[0] + t\n"
                           "\n"
                           "def inner(v):\n"
                           "  try:\n"
                           "    try:\n"
                           "      if v > 0:\n"
                           "        return \"deep\"\n"
                           "      \"shallow\"\n"
                           "    ensure:\n"
                           "      record(\"I\")\n"
                           "  ensure:\n"
                           "    record(\"O\")\n"
                           "\n"
                           "r = inner(1)\n"
                           "r + \":\" + cell[0]\n");
  expect(exec.ok(), "return-through-ensure probe should execute");
  const std::string text =
      string_value_text_or_die(exec.value, sputnik::bytecode::BcModule{}, exec);
  expect(text == "deep:IO",
         "return must run nested ensure bodies inner-to-outer");
}

void test_execute_zero_division_error() {
  const sputnik::runtime::ExecutionResult fault_exec =
      execute_emitted_init("1 / 0\n");
  expect(!fault_exec.ok() && fault_exec.fault.has_value() &&
             fault_exec.fault->error_name == "ZeroDivisionError",
         "unhandled division by zero should fault as ZeroDivisionError");

  const sputnik::runtime::ExecutionResult rescued =
      execute_emitted_init("def f():\n"
                           "  try:\n"
                           "    1 / 0\n"
                           "  rescue ZeroDivisionError |e|:\n"
                           "    e.message()\n"
                           "\n"
                           "f()\n");
  expect(rescued.ok(), "rescued division by zero should execute");
  const std::string text = string_value_text_or_die(
      rescued.value, sputnik::bytecode::BcModule{}, rescued);
  expect(text == "division by zero",
         "ZeroDivisionError should be rescuable with message");

  const sputnik::runtime::ExecutionResult modulo =
      execute_emitted_init("7 % 0\n");
  expect(!modulo.ok() && modulo.fault.has_value() &&
             modulo.fault->error_name == "ZeroDivisionError",
         "modulo by zero should fault as ZeroDivisionError");
}

void test_execute_checked_int_overflow() {
  const sputnik::runtime::ExecutionResult add_overflow =
      execute_emitted_init("9223372036854775807 + 1\n");
  expect(!add_overflow.ok() && add_overflow.fault.has_value() &&
             add_overflow.fault->error_name == "OverflowError",
         "checked Int64 add overflow should raise OverflowError");

  const sputnik::runtime::ExecutionResult mul_overflow =
      execute_emitted_init("4611686018427387904 * 4\n");
  expect(!mul_overflow.ok() && mul_overflow.fault.has_value() &&
             mul_overflow.fault->error_name == "OverflowError",
         "checked Int64 mul overflow should raise OverflowError");

  const sputnik::runtime::ExecutionResult div_overflow =
      execute_emitted_init("a = 0 - 9223372036854775807\n"
                           "b = a - 1\n"
                           "b / (0 - 1)\n");
  expect(!div_overflow.ok() && div_overflow.fault.has_value() &&
             div_overflow.fault->error_name == "OverflowError",
         "INT64_MIN / -1 should raise OverflowError");

  const sputnik::runtime::ExecutionResult shl_overflow =
      execute_emitted_init("1 << 63\n");
  expect(!shl_overflow.ok() && shl_overflow.fault.has_value() &&
             shl_overflow.fault->error_name == "OverflowError",
         "checked Int64 shift-left overflow should raise OverflowError");

  const sputnik::runtime::ExecutionResult pow_overflow =
      execute_emitted_init("3 ** 64\n");
  expect(!pow_overflow.ok() && pow_overflow.fault.has_value() &&
             pow_overflow.fault->error_name == "OverflowError",
         "checked Int64 pow overflow should raise OverflowError");

  const sputnik::runtime::ExecutionResult rescued =
      execute_emitted_init("def f():\n"
                           "  try:\n"
                           "    9223372036854775807 + 1\n"
                           "  rescue OverflowError |e|:\n"
                           "    \"caught: \" + e.message()\n"
                           "\n"
                           "f()\n");
  expect(rescued.ok(), "rescued overflow should execute");
  const std::string text = string_value_text_or_die(
      rescued.value, sputnik::bytecode::BcModule{}, rescued);
  expect(text == "caught: Int overflow in `+`",
         "OverflowError should be rescuable");

  const sputnik::runtime::ExecutionResult in_loop =
      execute_emitted_init("x = 9223372036854775800\n"
                           "i = 0\n"
                           "while i < 100:\n"
                           "  x = x + 1\n"
                           "  i = i + 1\n"
                           "x\n");
  expect(!in_loop.ok() && in_loop.fault.has_value() &&
             in_loop.fault->error_name == "OverflowError",
         "quickened loop add overflow should raise OverflowError");
}

void test_execute_numeric_profile_modes() {
  const sputnik::runtime::ExecutionResult wrap =
      execute_emitted_init("numeric:\n"
                           "  int: Int64\n"
                           "  overflow: wrapping\n"
                           "\n"
                           "9223372036854775807 + 1\n");
  expect(wrap.ok(), "wrapping profile should execute");
  expect(wrap.value.is_integer() &&
             wrap.value.as_integer() ==
                 std::numeric_limits<std::int64_t>::min(),
         "wrapping Int64 overflow wraps to INT64_MIN");

  const sputnik::runtime::ExecutionResult saturate =
      execute_emitted_init("numeric:\n"
                           "  int: Int8\n"
                           "  overflow: saturating\n"
                           "\n"
                           "a = 100 + 100\n"
                           "b = 0 - 100 - 100\n"
                           "a * 3 + b\n");
  expect(saturate.ok(), "saturating profile should execute");
  expect(saturate.value.is_integer() && saturate.value.as_integer() == -1,
         "saturating Int8: a==127, b==-128, 127*3 clamps to 127, "
         "127 + -128 == -1");

  const sputnik::runtime::ExecutionResult narrow_checked =
      execute_emitted_init("numeric:\n"
                           "  int: Int8\n"
                           "\n"
                           "100 + 100\n");
  expect(!narrow_checked.ok() && narrow_checked.fault.has_value() &&
             narrow_checked.fault->error_name == "OverflowError",
         "checked Int8 overflow raises OverflowError");
}

void test_execute_big_int_explicit_type() {
  const sputnik::runtime::ExecutionResult exec =
      execute_emitted_init("big = BigInt(9223372036854775807)\n"
                           "square = big * big\n"
                           "mixed = 5 + BigInt(10)\n"
                           "back = BigInt(42).to_int()\n"
                           "\"#{square}:#{mixed}:#{back}\"\n");
  expect(exec.ok(), "BigInt probe should execute");
  const std::string text =
      string_value_text_or_die(exec.value, sputnik::bytecode::BcModule{}, exec);
  expect(text == "85070591730234615847396907784232501249:15:42",
         "explicit BigInt arithmetic is exact and mixes with Int");

  const sputnik::runtime::ExecutionResult to_int_overflow = execute_emitted_init(
      "BigInt(\"123456789012345678901234567890\").to_int()\n");
  expect(!to_int_overflow.ok() && to_int_overflow.fault.has_value() &&
             to_int_overflow.fault->error_name == "OverflowError",
         "BigInt#to_int out of Int range raises OverflowError");

  const sputnik::runtime::ExecutionResult div_zero =
      execute_emitted_init("BigInt(1) / BigInt(0)\n");
  expect(!div_zero.ok() && div_zero.fault.has_value() &&
             div_zero.fault->error_name == "ZeroDivisionError",
         "BigInt division by zero raises ZeroDivisionError");
}

void test_execute_mixed_sign_division_semantics() {
  const sputnik::runtime::ExecutionResult exec =
      execute_emitted_init("a = 7 / (0 - 2)\n"
                           "b = 7 % (0 - 2)\n"
                           "c = 7 // (0 - 2)\n"
                           "d = (0 - 7) / 2\n"
                           "e = (0 - 7) % 2\n"
                           "f = (0 - 7) // 2\n"
                           "\"#{a}:#{b}:#{c}:#{d}:#{e}:#{f}\"\n");
  expect(exec.ok(), "mixed-sign division probe should execute");
  const std::string text =
      string_value_text_or_die(exec.value, sputnik::bytecode::BcModule{}, exec);
  expect(text == "-3:-1:-4:-3:1:-4",
         "`/` truncates while `%` and `//` floor (pinned semantics)");
}

void test_execute_module_init_calls_top_level_def() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def f(x):\n"
                                                    "  x + 42\n"
                                                    "\n"
                                                    "f(3)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id,
         "module init entry should exist");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "module init top-level def call failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 45,
         "module init should return top-level function result");
}

void test_execute_native_range_literal() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("(0..5).array\n");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "native Range prelude literal execution failed");
  expect(exec.value.is_list(), "native Range literal should materialize");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> items =
      exec.value.as_list();
  expect(items != nullptr && items->items.size() == 6,
         "native Range literal materialized item count");
  for (std::size_t i = 0; i < items->items.size(); ++i) {
    expect(items->items[i].is_integer() &&
               items->items[i].as_integer() == static_cast<std::int64_t>(i),
           "native Range literal materialized item");
  }

  emit_result = emit_ok("(5..1:-2).array\n");
  const sputnik::runtime::ExecutionResult descending =
      sputnik::runtime::execute_code(emit_result.module,
                                   emit_result.module.init.entry_code_id);
  expect(descending.ok(), "native descending Range literal execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue>
      descending_items = descending.value.as_list();
  expect(descending_items != nullptr && descending_items->items.size() == 3,
         "native descending Range materialized item count");
  expect(descending_items->items[0].as_integer() == 5 &&
             descending_items->items[1].as_integer() == 3 &&
             descending_items->items[2].as_integer() == 1,
         "native descending Range materialized values");

  emit_result = emit_ok("(0..5).lazy()\n");
  const sputnik::runtime::ExecutionResult lazy = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(lazy.ok(), "native Range lazy conversion failed");
  expect(sputnik::runtime::value_to_debug_string(lazy.value, &emit_result.module)
                 .find("Range") == std::string::npos,
         "native LazySeq should not be classified as a Range");
}

void test_execute_emitted_collection_literals() {
  sputnik::bytecode::EmitResult list_result = emit_ok("[1, 2 + 3]\n");
  sputnik::runtime::ExecutionResult list_exec = sputnik::runtime::execute_code(
      list_result.module, list_result.module.init.entry_code_id);
  expect(list_exec.ok(), "list literal execution failed");
  expect(list_exec.value.is_list(), "list literal should return list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list =
      list_exec.value.as_list();
  expect(list != nullptr && list->items.size() == 2, "list literal item count");
  expect(list->items[0].is_integer() && list->items[0].as_integer() == 1,
         "list literal first value");
  expect(list->items[1].is_integer() && list->items[1].as_integer() == 5,
         "list literal evaluates nested expression");

  sputnik::bytecode::EmitResult tuple_result = emit_ok("(1, 2)\n");
  sputnik::runtime::ExecutionResult tuple_exec = sputnik::runtime::execute_code(
      tuple_result.module, tuple_result.module.init.entry_code_id);
  expect(tuple_exec.ok(), "tuple literal execution failed");
  expect(tuple_exec.value.is_tuple(), "tuple literal should return tuple");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::TupleValue> tuple =
      tuple_exec.value.as_tuple();
  expect(tuple != nullptr && tuple->items.size() == 2,
         "tuple literal item count");
  expect(tuple->items[1].is_integer() && tuple->items[1].as_integer() == 2,
         "tuple literal second value");

  sputnik::bytecode::EmitResult set_result = emit_ok("{1, 1, 2}\n");
  const sputnik::bytecode::DecodeResult set_decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(set_result.module));
  expect(set_decoded.ok(),
         sputnik::bytecode::verify_errors_to_json(set_decoded.errors));
  sputnik::runtime::ExecutionResult set_exec = sputnik::runtime::execute_code(
      set_decoded.module, set_decoded.module.init.entry_code_id);
  expect(set_exec.ok(), "set literal execution failed");
  expect(set_exec.value.is_set(), "set literal should return set");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::SetValue> set =
      set_exec.value.as_set();
  expect(set != nullptr && set->items.size() == 2,
         "set literal collapses duplicate values");
  expect(set->items[0].is_integer() && set->items[0].as_integer() == 1,
         "set literal first value");
  expect(set->items[1].is_integer() && set->items[1].as_integer() == 2,
         "set literal second value");

  sputnik::bytecode::EmitResult map_result =
      emit_ok("{id: 1, id: 2, \"name\": :ok}\n");
  sputnik::runtime::ExecutionResult map_exec = sputnik::runtime::execute_code(
      map_result.module, map_result.module.init.entry_code_id);
  expect(map_exec.ok(), "map literal execution failed");
  expect(map_exec.value.is_map(), "map literal should return map");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::MapValue> map =
      map_exec.value.as_map();
  expect(map != nullptr && map->entries.size() == 2,
         "duplicate map key is replaced");
  expect(map->entries[0].symbol_id == symbol_id_or_die(map_result.module, "id"),
         "map id key");
  expect(map->entries[0].value.is_integer() &&
             map->entries[0].value.as_integer() == 2,
         "later duplicate map key wins");
  expect(map->entries[1].key.is_string() &&
             string_value_text_or_die(map->entries[1].key, map_result.module,
                                      map_exec) == "name",
         "string map key remains Str key");
  expect(map->entries[1].value.is_symbol() &&
             map->entries[1].value.as_symbol().symbol_id ==
                 symbol_id_or_die(map_result.module, "ok"),
         "symbol literal map value");

  sputnik::bytecode::EmitResult same_name_map_result =
      emit_ok("x = 42\n"
              "{a: 100500, x:}\n");
  sputnik::runtime::ExecutionResult same_name_map_exec =
      sputnik::runtime::execute_code(
          same_name_map_result.module,
          same_name_map_result.module.init.entry_code_id);
  expect(same_name_map_exec.ok(), "same-name map literal execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::MapValue> same_name_map =
      same_name_map_exec.value.as_map();
  expect(same_name_map != nullptr && same_name_map->entries.size() == 2,
         "same-name map entry count");
  expect(same_name_map->entries[1].symbol_id ==
             symbol_id_or_die(same_name_map_result.module, "x"),
         "same-name map key");
  expect(same_name_map->entries[1].value.is_integer() &&
             same_name_map->entries[1].value.as_integer() == 42,
         "same-name map reads local value");

  sputnik::bytecode::EmitResult index_store_result =
      emit_ok("items = [1, 2, 3]\n"
              "items[1] = 9\n"
              "lookup = {answer: 1}\n"
              "lookup[:answer] = items[1] + 1\n"
              "[items[0], items[1], lookup[:answer]]\n");
  sputnik::runtime::ExecutionResult index_store_exec =
      sputnik::runtime::execute_code(
          index_store_result.module,
          index_store_result.module.init.entry_code_id);
  expect(index_store_exec.ok(), "index assignment execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue>
      index_store_items = index_store_exec.value.as_list();
  expect(index_store_items != nullptr && index_store_items->items.size() == 3,
         "index assignment result shape");
  expect(index_store_items->items[0].as_integer() == 1 &&
             index_store_items->items[1].as_integer() == 9 &&
             index_store_items->items[2].as_integer() == 10,
         "index assignment mutates list and map");

  sputnik::bytecode::EmitResult size_property_result =
      emit_ok("items = [1, 2, 3]\n"
              "lookup = {a: 1, b: 2}\n"
              "[items.count, items.length, items.size, items.count(), "
              "items.length(), items.size(), lookup.count, lookup.length, "
              "lookup.size]\n");
  sputnik::runtime::ExecutionResult size_property_exec =
      sputnik::runtime::execute_code(
          size_property_result.module,
          size_property_result.module.init.entry_code_id);
  expect(size_property_exec.ok(), "collection size property execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> size_parts =
      size_property_exec.value.as_list();
  expect(size_parts != nullptr && size_parts->items.size() == 9,
         "collection size property result shape");
  for (const sputnik::runtime::Value &value : size_parts->items) {
    expect(value.is_integer() && value.as_integer() >= 2 &&
               value.as_integer() <= 3,
           "collection size property part");
  }
  for (std::size_t i = 0; i < 6; ++i) {
    expect(size_parts->items[i].as_integer() == 3,
           "sequence count/length/size property value");
  }
  for (std::size_t i = 6; i < 9; ++i) {
    expect(size_parts->items[i].as_integer() == 2,
           "map count/length/size property value");
  }

  sputnik::bytecode::EmitResult member_op_result =
      emit_ok("items = [1, 2, 3]\n"
              "lookup = {alpha: 1, beta: 2}\n"
              "[2 in items, items.contains?(2), items.include?(2), "
              "items.member?(2), items.includes?(2), 4 in items, "
              ":alpha in lookup, lookup.contains?(:alpha), "
              "lookup.include?(:alpha), lookup.member?(:alpha), "
              "lookup.includes?(:alpha), :missing in lookup]\n");
  sputnik::runtime::ExecutionResult member_op_exec = sputnik::runtime::execute_code(
      member_op_result.module, member_op_result.module.init.entry_code_id);
  expect(member_op_exec.ok(), "member op execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> member_parts =
      member_op_exec.value.as_list();
  expect(member_parts != nullptr && member_parts->items.size() == 12,
         "member op result shape");
  for (std::size_t i = 0; i < member_parts->items.size(); ++i) {
    expect(member_parts->items[i].is_bool(), "member op part should be bool");
  }
  for (std::size_t i = 0; i < 5; ++i) {
    expect(member_parts->items[i].as_bool(),
           "sequence member op aliases should agree");
  }
  expect(!member_parts->items[5].as_bool(),
         "sequence member op should reject absent value");
  for (std::size_t i = 6; i < 11; ++i) {
    expect(member_parts->items[i].as_bool(),
           "map member op aliases should agree");
  }
  expect(!member_parts->items[11].as_bool(),
         "map member op should reject absent key");

  sputnik::bytecode::EmitResult inline_if_result =
      emit_ok("if false then 1 else 2\n");
  sputnik::runtime::ExecutionResult inline_if_exec = sputnik::runtime::execute_code(
      inline_if_result.module, inline_if_result.module.init.entry_code_id);
  expect(inline_if_exec.ok(), "inline conditional execution failed");
  expect(inline_if_exec.value.is_integer() &&
             inline_if_exec.value.as_integer() == 2,
         "inline conditional returns selected branch");

  sputnik::bytecode::EmitResult conditional_list_result =
      emit_ok("x = 0\n"
              "[1, (x = 1) if false, 3, x]\n");
  sputnik::runtime::ExecutionResult conditional_list_exec =
      sputnik::runtime::execute_code(
          conditional_list_result.module,
          conditional_list_result.module.init.entry_code_id);
  expect(conditional_list_exec.ok(),
         "conditional list literal execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue>
      conditional_list = conditional_list_exec.value.as_list();
  expect(conditional_list != nullptr && conditional_list->items.size() == 3,
         "conditional list skips false element");
  expect(conditional_list->items[0].is_integer() &&
             conditional_list->items[0].as_integer() == 1,
         "conditional list first value");
  expect(conditional_list->items[1].is_integer() &&
             conditional_list->items[1].as_integer() == 3,
         "conditional list keeps following value");
  expect(conditional_list->items[2].is_integer() &&
             conditional_list->items[2].as_integer() == 0,
         "conditional list does not evaluate skipped value");

  sputnik::bytecode::EmitResult conditional_set_result =
      emit_ok("{1, 2 if false, 3 unless false}\n");
  sputnik::runtime::ExecutionResult conditional_set_exec =
      sputnik::runtime::execute_code(
          conditional_set_result.module,
          conditional_set_result.module.init.entry_code_id);
  expect(conditional_set_exec.ok(), "conditional set literal execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::SetValue> conditional_set =
      conditional_set_exec.value.as_set();
  expect(conditional_set != nullptr && conditional_set->items.size() == 2,
         "conditional set applies if and unless");

  sputnik::bytecode::EmitResult conditional_map_result =
      emit_ok("x = 0\n"
              "[x, {a: 1, b: (x = 1) if false, c: 3}]\n");
  sputnik::runtime::ExecutionResult conditional_map_exec =
      sputnik::runtime::execute_code(
          conditional_map_result.module,
          conditional_map_result.module.init.entry_code_id);
  expect(conditional_map_exec.ok(), "conditional map literal execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue>
      conditional_map_pair = conditional_map_exec.value.as_list();
  expect(conditional_map_pair != nullptr &&
             conditional_map_pair->items.size() == 2,
         "conditional map result pair");
  expect(conditional_map_pair->items[0].is_integer() &&
             conditional_map_pair->items[0].as_integer() == 0,
         "conditional map does not evaluate skipped value");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::MapValue> conditional_map =
      conditional_map_pair->items[1].as_map();
  expect(conditional_map != nullptr && conditional_map->entries.size() == 2,
         "conditional map skips false entry");
  expect(conditional_map->entries[0].symbol_id ==
             symbol_id_or_die(conditional_map_result.module, "a"),
         "conditional map first key");
  expect(conditional_map->entries[1].symbol_id ==
             symbol_id_or_die(conditional_map_result.module, "c"),
         "conditional map keeps later key");
}

void test_execute_emitted_v20_7_spread() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def collect(a, b, c):\n"
                                                    "  [a, b, c]\n"
                                                    "\n"
                                                    "def probe():\n"
                                                    "  args = [2, 3]\n"
                                                    "  collect(1, *args)\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "positional spread probe method exists");
  sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "positional call spread execution failed");
  expect(exec.value.is_list(), "positional call spread returns list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> call_items =
      exec.value.as_list();
  expect(call_items != nullptr && call_items->items.size() == 3,
         "positional call spread result count");
  expect(call_items->items[0].as_integer() == 1 &&
             call_items->items[1].as_integer() == 2 &&
             call_items->items[2].as_integer() == 3,
         "positional call spread result values");

  emit_result = emit_ok("class Config:\n"
                        "  class_method def build(x, alpha:, beta: 2):\n"
                        "    x + alpha + beta\n"
                        "\n"
                        "def probe():\n"
                        "  opts = {alpha: 5, beta: 6}\n"
                        "  Config.build(4, **opts)\n");
  method = method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "keyword spread probe method exists");
  exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "keyword call spread execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 15,
         "keyword call spread binds keyword entries");

  emit_result = emit_ok("class Config:\n"
                        "  class_method def build(x, alpha:, beta: 2):\n"
                        "    x + alpha + beta\n"
                        "\n"
                        "def probe():\n"
                        "  opts = {\"alpha\": 5, \"beta\": 6}\n"
                        "  Config.build(4, **opts)\n");
  method = method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "keyword string spread probe method exists");
  exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "keyword string-key spread execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 15,
         "keyword spread converts string keys to keyword names");

  emit_result = emit_ok("class Config:\n"
                        "  class_method def pack(a, b:, x:, y:):\n"
                        "    [a, b, x, y]\n"
                        "\n"
                        "def probe():\n"
                        "  b = 5\n"
                        "  x = 42\n"
                        "  y = 6\n"
                        "  paren = Config.pack(1, b:, x:, y:)\n"
                        "  bare = Config.pack 1, b:, x:, y:\n"
                        "  [paren[0], paren[1], paren[2], bare[2], bare[3]]\n");
  method = method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "same-name keyword probe method exists");
  exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "same-name keyword call execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue>
      same_name_call_items = exec.value.as_list();
  expect(same_name_call_items != nullptr &&
             same_name_call_items->items.size() == 5,
         "same-name keyword result count");
  expect(same_name_call_items->items[0].as_integer() == 1 &&
             same_name_call_items->items[1].as_integer() == 5 &&
             same_name_call_items->items[2].as_integer() == 42 &&
             same_name_call_items->items[3].as_integer() == 42 &&
             same_name_call_items->items[4].as_integer() == 6,
         "same-name keyword args read locals");

  emit_result = emit_ok("def pack(a, b:, x:, y:):\n"
                        "  [a, b, x, y]\n"
                        "\n"
                        "def probe():\n"
                        "  b = 5\n"
                        "  x = 42\n"
                        "  y = 6\n"
                        "  paren = pack(1, b:, x:, y:)\n"
                        "  bare = pack 1, b:, x:, y:\n"
                        "  [paren[0], paren[1], paren[2], bare[2], bare[3]]\n");
  method = method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "same-name closure keyword probe method exists");
  exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "same-name closure keyword call execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue>
      same_name_closure_items = exec.value.as_list();
  expect(same_name_closure_items != nullptr &&
             same_name_closure_items->items.size() == 5,
         "same-name closure keyword result count");
  expect(same_name_closure_items->items[0].as_integer() == 1 &&
             same_name_closure_items->items[1].as_integer() == 5 &&
             same_name_closure_items->items[2].as_integer() == 42 &&
             same_name_closure_items->items[3].as_integer() == 42 &&
             same_name_closure_items->items[4].as_integer() == 6,
         "same-name closure keyword args read locals");

  emit_result = emit_ok("[1, *[2, 3], *(4..5)]\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "array spread execution failed");
  expect(exec.value.is_list(), "array spread returns list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> array_items =
      exec.value.as_list();
  expect(array_items != nullptr && array_items->items.size() == 5,
         "array spread item count");
  for (std::size_t i = 0; i < array_items->items.size(); ++i) {
    expect(array_items->items[i].is_integer() &&
               array_items->items[i].as_integer() ==
                   static_cast<std::int64_t>(i + 1U),
           "array spread item value");
  }

  emit_result = emit_ok("{1, *[1, 2, 3]}\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "set spread execution failed");
  expect(exec.value.is_set(), "set spread returns set");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::SetValue> set_items =
      exec.value.as_set();
  expect(set_items != nullptr && set_items->items.size() == 3,
         "set spread collapses duplicates");

  emit_result = emit_ok("{a: 1, **{a: 2, b: 3}}\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "map spread execution failed");
  expect(exec.value.is_map(), "map spread returns map");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::MapValue> map_items =
      exec.value.as_map();
  expect(map_items != nullptr && map_items->entries.size() == 2,
         "map spread entry count");
  expect(map_items->entries[0].symbol_id ==
             symbol_id_or_die(emit_result.module, "a"),
         "map spread keeps first key order");
  expect(map_items->entries[0].value.as_integer() == 2,
         "map spread overwrites duplicate key");
  expect(map_items->entries[1].symbol_id ==
             symbol_id_or_die(emit_result.module, "b"),
         "map spread appends new key");

  emit_result = emit_ok("[*(1..)]\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "InfiniteCollectionError",
         "open-ended range spread is rejected");

  emit_result = emit_ok("class Config:\n"
                        "  class_method def build(alpha:):\n"
                        "    alpha\n"
                        "\n"
                        "def probe():\n"
                        "  opts = {\"bad name\": 5}\n"
                        "  Config.build(**opts)\n");
  method = method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "keyword spread invalid key probe exists");
  exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "KeywordArgumentError",
         "keyword spread rejects non-convertible string keys");

  emit_result = emit_ok("class Config:\n"
                        "  class_method def build(alpha:):\n"
                        "    alpha\n"
                        "\n"
                        "def probe():\n"
                        "  opts = {\"alpha\": 5}\n"
                        "  Config.build(alpha: 1, **opts)\n");
  method = method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "keyword spread duplicate probe exists");
  exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "KeywordArgumentError",
         "keyword spread rejects duplicate converted keys");
}

void test_execute_emitted_v20_6_value_keyed_maps() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "k = \"dyn\"\n"
      "m = {1: 10, 1.0: 20, \"name\": 30, (k): 40, [1, 2]: 50}\n"
      "s = {[1, 2], (1, 2), 1, 1.0}\n"
      "tm = Map{\"typed\": 7}\n"
      "ts = Set{1, 1.0, [1, 2], (1, 2)}\n"
      "r = {(1..3): 60}\n"
      // v20.7/v20.8: ordinary maps are name-indifferent, so a `:name` symbol
      // probe now resolves the string key "name" (was null under exact-key).
      "if m[1] == 20 and m[1.0] == 20 and m[\"name\"] == 30 and "
      "m[?:name] == 30 and m[k] == 40 and m[(1, 2)] == 50 and "
      "m[[1, 2]] == 50 and m.keys().count() == 4 and s.count() == 2 and "
      "tm[\"typed\"] == 7 and ts.count() == 2 and r[(1..3)] == 60:\n"
      "  42\n"
      "else:\n"
      "  0\n");
  expect(exec.ok(), "v20.6 value-keyed map probe should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "v20.6 value-keyed map probe result");
}

void test_top_level_function_closure_captures_sibling_function() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def tap(x):\n"
                                                    "  x\n"
                                                    "\n"
                                                    "def describe(a):\n"
                                                    "  tap(a)\n"
                                                    "\n"
                                                    "describe(7)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "top-level function sibling capture failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 7,
         "top-level function should call captured sibling function");
}

void test_execute_emitted_callable_references() {
  sputnik::bytecode::EmitResult emitted = emit_ok(
      "def handler(value):\n"
      "  value * 2\n"
      "\n"
      "class User:\n"
      "  attr value\n"
      "  def init(@value)\n"
      "  def scale(factor): @value * factor\n"
      "  class_method def build(value): User(value)\n"
      "\n"
      "target = &handler\n"
      "class_target = &User.build\n"
      "instance_target = &User#scale\n"
      "user = class_target(6)\n"
      "target(10) + instance_target(user, 3) + user.value\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emitted.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "callable references should execute after serialization");
  expect(exec.value.is_integer() && exec.value.as_integer() == 44,
         "binding, class-side, and unbound instance refs preserve calls");

  const sputnik::runtime::ExecutionResult wrong_receiver = execute_emitted_init(
      "class User:\n"
      "  def value(): 1\n"
      "class Other\n"
      "target = &User#value\n"
      "target(Other())\n");
  expect(!wrong_receiver.ok() && wrong_receiver.fault.has_value() &&
             wrong_receiver.fault->error_name == "TypeError",
         "unbound instance callable rejects a receiver of another class");
}

void test_direct_top_level_method_entry_materializes_module_captures() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def helper(value):\n"
                                                    "  value + 1\n"
                                                    "\n"
                                                    "def main():\n"
                                                    "  helper(41)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  const sputnik::bytecode::BcMethod *main_method =
      method_by_name(decoded.module, "main");
  expect(main_method != nullptr, "direct entry main method exists");
  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(decoded.module, main_method->entry_code_id);
  expect(exec.ok(),
         "direct top-level method entry should materialize module captures");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "direct top-level method entry should call captured sibling helper");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  const sputnik::runtime::ExecutionResult init =
      world.execute(decoded.module.init.entry_code_id);
  expect(init.ok(), "module init should persist top-level bindings");
  const sputnik::runtime::ExecutionResult after_init =
      world.execute(main_method->entry_code_id);
  expect(after_init.ok(),
         "direct top-level method entry should reuse persisted captures");
  expect(after_init.value.is_integer() && after_init.value.as_integer() == 42,
         "direct top-level method after init should call sibling helper");
}

void test_top_level_function_self_recursion() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def fact(n):\n"
                                                    "  if n == 0:\n"
                                                    "    1\n"
                                                    "  else:\n"
                                                    "    n * fact(n - 1)\n"
                                                    "\n"
                                                    "fact(5)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "top-level recursive function failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 120,
         "top-level recursive function should return factorial");
}

void test_top_level_clause_function_self_recursion() {
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("def fact(0): 1\n"
              "def fact(n) if n > 0: n * fact(n - 1)\n"
              "\n"
              "fact(5)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "top-level recursive clause function failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 120,
         "top-level recursive clause function should return factorial");
}

void test_top_level_plain_def_fallback_clause_recursion() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def frac(x):\n"
                                                    "  x * frac(x - 1)\n"
                                                    "\n"
                                                    "def frac(2):\n"
                                                    "  2\n"
                                                    "\n"
                                                    "frac(5)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "plain def fallback clause recursion failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 120,
         "plain def fallback clause recursion should return factorial");
}

void test_top_level_guarded_clause_function_self_recursion() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def frac(x) if x > 0:\n"
                                                    "  x * frac(x - 1)\n"
                                                    "\n"
                                                    "def frac(0): 1\n"
                                                    "\n"
                                                    "frac(5)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "guarded recursive clause function failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 120,
         "guarded recursive clause function should return factorial");
}

void test_top_level_clause_function_self_recursion_base_one_orders() {
  sputnik::bytecode::EmitResult recursive_first =
      emit_ok("def fact(x) if x > 1: x * fact(x - 1)\n"
              "def fact(1): 1\n"
              "\n"
              "fact(5)\n");
  sputnik::bytecode::DecodeResult decoded = sputnik::bytecode::deserialize_module(
      sputnik::bytecode::serialize_module(recursive_first.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(exec.ok(), "recursive-first base-one clause recursion failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 120,
         "recursive-first base-one clause recursion should return factorial");

  sputnik::bytecode::EmitResult base_first =
      emit_ok("def fact(1): 1\n"
              "def fact(x) if x > 1: x * fact(x - 1)\n"
              "\n"
              "fact(5)\n");
  decoded = sputnik::bytecode::deserialize_module(
      sputnik::bytecode::serialize_module(base_first.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  exec = sputnik::runtime::execute_code(decoded.module,
                                      decoded.module.init.entry_code_id);
  expect(exec.ok(), "base-first base-one clause recursion failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 120,
         "base-first base-one clause recursion should return factorial");
}

void test_top_level_clause_function_miss_raises_match_error() {
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("def fact(x) if x > 1: x * fact(x - 1)\n"
              "def fact(0): 1\n"
              "\n"
              "fact(5)\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      decoded.module, decoded.module.init.entry_code_id);
  expect(!exec.ok(), "uncovered clause recursion should fail");
  expect(exec.fault.has_value() && exec.fault->error_name == "MatchError",
         "uncovered clause recursion should raise MatchError");
}

void test_runtime_capability_checks() {
  sputnik::bytecode::BcModule module;
  module.capabilities.push_back(
      sputnik::capability::make_capability("fs.read", "./data"));

  sputnik::runtime::RuntimeWorldOptions options;
  options.capability_grants.push_back(
      sputnik::capability::make_capability("fs.read", "./data"));
  sputnik::runtime::RuntimeWorld world(module, std::move(options));

  const sputnik::runtime::RuntimeCapabilityCheckResult allowed =
      world.check_capability("fs.read", "./data/orders.csv");
  expect(allowed.ok, "runtime capability should allow granted path");
  const sputnik::runtime::RuntimeCapabilityCheckResult denied =
      world.check_capability("fs.read", "./private/orders.csv");
  expect(!denied.ok && denied.error_name == "CapabilityError",
         "runtime capability should deny ungranted path");
  const sputnik::runtime::RuntimeCapabilityResolution resolution =
      world.capability_resolution();
  expect(resolution.ok, "runtime capability resolution should be satisfied");

  sputnik::runtime::RuntimeWorld denied_world(module);
  const sputnik::runtime::RuntimeCapabilityCheckResult missing =
      denied_world.check_capability("fs.read", "./data/orders.csv");
  expect(!missing.ok && missing.error_name == "CapabilityError",
         "default runtime world should deny requested host resources");
}

void test_runtime_effect_checks() {
  sputnik::bytecode::BcModule module;
  module.effects.push_back(sputnik::effect::make_effect_summary(
      "clocky", "function", {"time"}, {"time"}, true));

  sputnik::runtime::RuntimeWorldOptions options;
  options.enforce_effects = true;
  options.allowed_effects = {"time"};
  sputnik::runtime::RuntimeWorld world(module, options);
  const sputnik::runtime::RuntimeEffectValidation validation =
      world.effect_validation();
  expect(validation.ok, "matching declared/observed effects should validate");

  const sputnik::runtime::RuntimeEffectCheckResult allowed =
      world.check_effects({"time"});
  expect(allowed.ok, "runtime effect allowance should accept time");
  const sputnik::runtime::RuntimeEffectCheckResult denied =
      world.check_effects({"fs"});
  expect(!denied.ok && denied.error_name == "EffectViolationError",
         "runtime effect allowance should reject fs");

  sputnik::bytecode::BcModule mismatch;
  mismatch.effects.push_back(sputnik::effect::make_effect_summary(
      "bad", "function", {}, {"time"}, true));
  sputnik::runtime::RuntimeWorld mismatch_world(mismatch);
  const sputnik::runtime::RuntimeEffectValidation mismatch_validation =
      mismatch_world.effect_validation();
  expect(!mismatch_validation.ok,
         "runtime effect validation should catch row mismatch");
}

void test_runtime_replay_trace_recording_and_divergence() {
  sputnik::bytecode::BcModule module;
  module.capabilities.push_back(
      sputnik::capability::make_capability("fs.read", "./data"));

  sputnik::runtime::RuntimeWorldOptions options;
  options.record_replay_trace = true;
  options.trace_id = "trace-test";
  options.virtual_time_start = 10;
  options.capability_grants.push_back(
      sputnik::capability::make_capability("fs.read", "./data"));
  sputnik::runtime::RuntimeWorld world(module, options);

  expect(world.check_capability("fs.read", "./data/orders.csv").ok,
         "replay trace setup capability should pass");
  expect(world.check_effects({"time"}).ok,
         "replay trace setup effect check should pass");
  expect(world.freeze_world().ok(), "replay trace setup freeze should pass");

  const sputnik::runtime::RuntimeReplayTrace trace = world.replay_trace();
  expect(trace.events.size() == 4, "runtime trace should record four events");
  expect(trace.events[0].name == "loader.module.load" &&
             trace.events[1].name == "capability.check" &&
             trace.events[2].name == "effect.boundary" &&
             trace.events[3].name == "world.freeze",
         "runtime trace event order should be deterministic");
  expect(trace.events[0].timestamp_or_virtual_time == 10 &&
             trace.events[3].timestamp_or_virtual_time == 13,
         "runtime trace should use deterministic virtual time");

  const std::string serialized = sputnik::replay::serialize_trace(trace);
  const sputnik::replay::ReplayTraceParseResult parsed =
      sputnik::replay::parse_trace(serialized);
  expect(parsed.ok(), "serialized runtime replay trace should parse");
  expect(sputnik::replay::compare_traces(trace, parsed.trace).ok,
         "parsed runtime trace should match original");

  sputnik::runtime::RuntimeWorldOptions replay_options = options;
  replay_options.enforce_replay = true;
  replay_options.expected_replay = trace;
  sputnik::runtime::RuntimeWorld replay_world(module, replay_options);
  replay_world.check_capability("fs.read", "./data/orders.csv");
  replay_world.check_effects({"time"});
  replay_world.freeze_world();
  expect(replay_world.replay_validation().ok,
         "matching runtime replay should validate");

  sputnik::runtime::RuntimeWorld diverged_world(module, replay_options);
  diverged_world.check_effects({"time"});
  const sputnik::runtime::RuntimeReplayValidation diverged =
      diverged_world.replay_validation();
  expect(!diverged.ok && !diverged.diagnostics.empty() &&
             diverged.diagnostics[0].error_name == "ReplayDivergenceError",
         "divergent runtime replay should report ReplayDivergenceError");
}

void test_runtime_schema_and_table_metadata() {
  sputnik::bytecode::BcModule module;
  sputnik::data::SchemaDefinition order_v1;
  order_v1.name = "Order";
  order_v1.version = 1;
  order_v1.fields.push_back({"id",
                             "integer",
                             true,
                             false,
                             {},
                             sputnik::data::kSchemaFieldFlagPrimaryKey});
  order_v1.fields.push_back({"amount", "float", true, false, {}, 0});
  sputnik::data::SchemaDefinition order_v2 = order_v1;
  order_v2.version = 2;
  order_v2.fields.push_back({"status", "string", false, false, "new", 0});
  module.schemas = {order_v1, order_v2};
  module.schema_migrations.push_back(
      {"Order", 1, 2, "compatible",
       sputnik::data::kSchemaMigrationFlagCompatible});
  sputnik::data::TablePlan plan;
  plan.plan_id = "orders.high_value";
  plan.op = "filter";
  plan.input_refs = {"orders"};
  plan.arguments = {"amount > 100"};
  plan.column_dependencies = {{"orders", "amount"}};
  plan.flags = sputnik::data::kTablePlanFlagLazy;
  module.table_plans.push_back(plan);

  sputnik::runtime::RuntimeWorld world(module);
  expect(world.schema_validation().ok,
         "runtime schema metadata should validate");
  expect(world.table_plan_validation().ok,
         "runtime table metadata should validate");
  expect(world.table_plan_validation().plans.size() == 1,
         "runtime table plan should be exposed");
  expect(sputnik::data::table_plan_fingerprint(
             world.table_plan_validation().plans[0])
                 .size() == 64,
         "runtime table plan fingerprint should be sha256 hex");

  const sputnik::runtime::RuntimePackageMirror mirror = world.package_mirror();
  expect(mirror.schemas.size() == 2 && mirror.schema_migrations.size() == 1 &&
             mirror.table_plans.size() == 1,
         "runtime mirror should expose W11.4 metadata");

  sputnik::bytecode::BcModule invalid = module;
  invalid.schemas[1].fields.back().required = true;
  invalid.schemas[1].fields.back().default_value.clear();
  sputnik::runtime::RuntimeWorld invalid_world(invalid);
  expect(!invalid_world.schema_validation().ok,
         "runtime schema validation should reject incompatible migration");
}

void test_runtime_wasm_and_accelerator_metadata() {
  sputnik::bytecode::BcModule module;

  sputnik::wasm_accel::WasmInterfaceEntry import_entry;
  import_entry.name = "fs.read";
  import_entry.kind = "resource";
  import_entry.type_signature = "resource";
  import_entry.capability =
      sputnik::capability::make_capability("fs.read", "./data");

  sputnik::wasm_accel::WasmInterfaceEntry export_entry;
  export_entry.name = "normalize";
  export_entry.kind = "func";
  export_entry.type_signature = "(Order) -> Order";
  export_entry.schema_name = "Order";

  sputnik::wasm_accel::WasmComponent component;
  component.name = "analytics.plugin";
  component.world = "analytics-plugin";
  component.flags = sputnik::wasm_accel::kWasmComponentFlagFrozenWorld |
                    sputnik::wasm_accel::kWasmComponentFlagRawFfiDenied |
                    sputnik::wasm_accel::kWasmComponentFlagWorldMutationDenied;
  component.imports.push_back(import_entry);
  component.exports.push_back(export_entry);
  module.wasm_components.push_back(component);

  sputnik::wasm_accel::AcceleratorKernel kernel;
  kernel.kernel_id = "scale.f32";
  kernel.entry = "scale";
  kernel.target = "gpu";
  kernel.effect_row = {"gpu"};
  kernel.params.push_back({"xs", "Tensor[F32]", "device", 0});
  kernel.params.push_back({"factor", "F32", "scalar", 0});
  module.accelerator_kernels.push_back(kernel);

  sputnik::runtime::RuntimeWorld world(module);
  expect(world.wasm_validation().ok, "runtime wasm metadata should validate");
  expect(world.accelerator_validation().ok,
         "runtime accelerator metadata should validate");

  const sputnik::runtime::RuntimePackageMirror mirror = world.package_mirror();
  expect(mirror.wasm_components.size() == 1 &&
             mirror.accelerator_kernels.size() == 1,
         "runtime mirror should expose W11.5 metadata");

  sputnik::bytecode::BcModule invalid = module;
  invalid.accelerator_kernels[0].forbidden_features.push_back(
      "dynamic_dispatch");
  sputnik::runtime::RuntimeWorld invalid_world(invalid);
  expect(!invalid_world.accelerator_validation().ok,
         "runtime accelerator validation should reject dynamic dispatch");
}

void test_runtime_modern_profile_metadata() {
  sputnik::bytecode::BcModule module;

  sputnik::modern::AgentSymbol symbol;
  symbol.symbol_id = "main::compute";
  symbol.name = "compute";
  symbol.kind = "function";
  symbol.module = "main";
  symbol.visibility = "public";
  module.agent_symbols.push_back(symbol);

  sputnik::modern::ContractSpec contract;
  contract.owner = "Account.withdraw";
  contract.kind = "require";
  contract.expression = "amount > 0";
  module.contracts.push_back(contract);

  module.privacy_labels.push_back({"pii", "pii", 0});
  module.privacy_policies.push_back(
      {"PrivateAudit", "redact", "pii", {}, 0, 0});
  sputnik::modern::LineageNode lineage;
  lineage.node_id = "transform.users";
  lineage.kind = "transform";
  lineage.output = "users.redacted";
  lineage.labels = {"pii"};
  module.lineage_nodes.push_back(lineage);

  sputnik::modern::WorkflowStep step;
  step.workflow = "ImportOrders";
  step.name = "commit";
  step.effect_row = {"db"};
  step.idempotency_key = "batch-1";
  module.workflow_steps.push_back(step);

  sputnik::runtime::RuntimeWorld world(module);
  expect(world.agent_validation().ok, "runtime agent metadata should validate");
  expect(world.contract_validation().ok,
         "runtime contract metadata should validate");
  expect(world.privacy_validation().ok,
         "runtime privacy metadata should validate");
  expect(world.workflow_validation().ok,
         "runtime workflow metadata should validate");

  const sputnik::runtime::RuntimePackageMirror mirror = world.package_mirror();
  expect(mirror.agent_symbols.size() == 1 && mirror.contracts.size() == 1 &&
             mirror.privacy_labels.size() == 1 &&
             mirror.workflow_steps.size() == 1,
         "runtime mirror should expose W11.6 metadata");

  sputnik::bytecode::BcModule invalid = module;
  invalid.workflow_steps[0].name = "";
  sputnik::runtime::RuntimeWorld invalid_world(invalid);
  expect(!invalid_world.workflow_validation().ok,
         "runtime workflow validation should reject malformed steps");
}

void test_branching_and_last_result() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def flag(x):\n"
                                                          "  if x:\n"
                                                          "    1\n"
                                                          "  else:\n"
                                                          "    0\n");
  expect(emit_result.module.methods.size() == 1, "expected one flag method");

  const std::uint32_t code_id = emit_result.module.methods[0].entry_code_id;
  const sputnik::runtime::ExecutionResult when_true =
      sputnik::runtime::execute_code(emit_result.module, code_id,
                                   {sputnik::runtime::Value::boolean(true)});
  expect(when_true.ok(), "flag(true) execution failed");
  expect(when_true.value.is_integer() && when_true.value.as_integer() == 1,
         "flag(true) should return 1");

  const sputnik::runtime::ExecutionResult when_false =
      sputnik::runtime::execute_code(emit_result.module, code_id,
                                   {sputnik::runtime::Value::boolean(false)});
  expect(when_false.ok(), "flag(false) execution failed");
  expect(when_false.value.is_integer() && when_false.value.as_integer() == 0,
         "flag(false) should return 0");

  const sputnik::runtime::ExecutionResult when_null =
      sputnik::runtime::execute_code(emit_result.module, code_id,
                                   {sputnik::runtime::Value::null()});
  expect(when_null.ok(), "flag(null) execution failed");
  expect(when_null.value.is_integer() && when_null.value.as_integer() == 0,
         "flag(null) should treat null as falsey");
}

void test_condition_publishes_last_result() {
  std::ifstream source_file("tests/fixtures/last_result_conditions/main.s");
  expect(source_file.good(), "last-result condition fixture exists");
  const std::string source((std::istreambuf_iterator<char>(source_file)),
                           std::istreambuf_iterator<char>());
  const auto result = execute_emitted_init(source + "\nmain()\n");
  expect(result.ok(), result.fault.has_value() ? result.fault->message
                                             : "last-result condition execution");
  expect(result.value.is_integer() && result.value.as_integer() == 42,
         "conditions publish their final result without changing logical operands");
}

void test_manual_closure_call_and_capture() {
  using namespace sputnik::bytecode;

  BcModule module;
  Constant five;
  five.kind = ConstantKind::Integer;
  five.int_value = 5;
  module.const_pool.push_back(five);

  BcCode outer;
  outer.code_id = 1;
  outer.kind = CodeKind::Method;
  outer.reg_count = 3;
  outer.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  outer.instructions.push_back(
      {Opcode::MakeClosure,
       {{1, false}, {2, false}, {1, false}, {0, false}, {0, false}}});
  outer.instructions.push_back({Opcode::Call,
                                {{2, false},
                                 {1, false},
                                 {0, false},
                                 {0, false},
                                 {-1, true},
                                 {0, false}}});
  outer.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode inner;
  inner.code_id = 2;
  inner.kind = CodeKind::Block;
  inner.reg_count = 1;
  inner.instructions.push_back({Opcode::LoadUpval, {{0, false}, {0, false}}});
  inner.instructions.push_back({Opcode::Return, {{0, false}}});

  module.code_objects = {outer, inner};

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1);
  expect(exec.ok(), "manual closure execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 5,
         "manual closure should return captured integer");
}

void test_runtime_uninitialized_register_read_raises_name_error() {
  using namespace sputnik::bytecode;

  BcModule module;
  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 2;
  code.instructions.push_back({Opcode::Move, {{1, false}, {0, false}}});
  code.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects.push_back(code);

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1);
  expect(!exec.ok(), "uninitialized register read should fail");
  expect(exec.fault->error_name == "NameError",
         "uninitialized register read should surface NameError");
}

void test_runtime_string_interpolation_and_conversions() {
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("(\"#{1 + 2}\" == \"3\") and "
              "(\"#{null}\" == \"null\") and "
              "(\"#{true}\" == \"true\") and "
              "(\"#{false}\" == \"false\") and "
              "(\"#{1 + 2} #{$_}\" == \"3 3\") and "
              "(\"123\".to_int() == 123) and "
              "(123.to_str() == \"123\") and "
              "(5.6.to_str() == \"5.6\") and "
              "(\"true\".to_bool() == true) and "
              "(\"false\".to_bool() == false) and "
              "(42.str == \"42\") and "
              "(\"123\".int == 123) and "
              "(\"3.5\".float == 3.5) and "
              "(\"true\".bool == true) and "
              "(\"answer\".symbol == :answer) and "
              "((1, 2).array == (1, 2).to_array()) and "
              "([1, 2].tuple == [1, 2].to_tuple()) and "
              "([1, 2].set == [1, 2].to_set()) and "
              "([(:answer, 42)].map == [(:answer, 42)].to_map()) and "
              "(Int(\"123\") == 123) and "
              "(Str(42) == \"42\") and "
              "(Sputnik.stringify(123, mode: :display) == \"123\")\n");
  expect(emit_result.module.init.has_entry_code_id,
         "conversion/interpolation module init exists");
  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "conversion/interpolation execution failed");
  expect(exec.value.is_bool() && exec.value.as_bool(),
         "conversion/interpolation predicates should all hold");

  emit_result = emit_ok("5.6.to_str()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "float to_str execution failed");
  expect(sputnik::runtime::value_to_debug_string(
             exec.value, &emit_result.module, &exec.runtime_strings,
             &exec.runtime_symbols) == "\"5.6\"",
         "runtime-created to_str result should remain printable");

  emit_result = emit_ok("\"fresh-runtime-symbol\".symbol\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "symbol property conversion execution failed");
  expect(sputnik::runtime::value_to_debug_string(
             exec.value, &emit_result.module, &exec.runtime_strings,
             &exec.runtime_symbols) == ":fresh-runtime-symbol",
         "runtime-created symbol result should remain printable");

  emit_result = emit_ok("\"abc\".to_int()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "ValueError",
         "invalid integer string should raise ValueError");

  emit_result = emit_ok("[].to_int()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "TypeError",
         "unsupported to_int source should raise TypeError");

  emit_result = emit_ok("6.str()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "NoMethodError",
         "conversion property aliases should not become ordinary methods");
}

void test_runtime_present_absent_predicates() {
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Item\n"
              "class Hidden:\n"
              "  def present?(): false\n"
              "  def absent?(): true\n"
              "null.absent? and "
              "false.absent? and "
              "true.present? and "
              "0.present? and "
              "\"\".absent? and "
              "\"sputnik\".present? and "
              "[].absent? and "
              "[1].present? and "
              "{}.absent? and "
              "{a: 1}.present? and "
              "(1..0).absent? and "
              "(1..2).present? and "
              "Item().present? and Item().absent? == false and "
              "Hidden().absent?\n");
  expect(emit_result.module.init.has_entry_code_id,
         "present?/absent? module init exists");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "present?/absent? execution failed");
  expect(exec.value.is_bool() && exec.value.as_bool(),
         "present?/absent? predicates should follow truthy non-empty semantics");
}

void test_runtime_text_output_helpers_and_io_sinks() {
  sputnik::bytecode::EmitResult xterm_emit =
      emit_ok("io.Buffer.new().xterm?\n");
  sputnik::runtime::ExecutionResult xterm_exec = sputnik::runtime::execute_code(
      xterm_emit.module, xterm_emit.module.init.entry_code_id);
  expect(xterm_exec.ok() && xterm_exec.value.is_bool() &&
             !xterm_exec.value.as_bool(),
         "buffer writers should report that xterm output is unavailable");

  sputnik::bytecode::EmitResult emit_result = emit_ok("print \"hello\"\n"
                                                    "x = p \"debug\"\n"
                                                    "pp([1, 2])\n"
                                                    "x\n");
  std::shared_ptr<sputnik::runtime::RuntimeTextWriter> stdout_buffer =
      sputnik::runtime::RuntimeTextWriter::buffer();
  {
    sputnik::runtime::RuntimeOutputScope scope(stdout_buffer, {});
    const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
        emit_result.module, emit_result.module.init.entry_code_id);
    expect(exec.ok(), "print/p/pp command-form execution failed");
    expect(exec.value.is_string(), "p should return its single argument");
  }
  const std::string output = stdout_buffer->to_string();
  expect(output.find("hello\n\"debug\"\n") == 0U,
         "print and p should write display/inspect lines");
  expect(output.find("[\n  1,\n  2,\n]") != std::string::npos,
         "pp should write structured pretty output");

  emit_result = emit_ok("print()\n");
  stdout_buffer = sputnik::runtime::RuntimeTextWriter::buffer();
  {
    sputnik::runtime::RuntimeOutputScope scope(stdout_buffer, {});
    const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
        emit_result.module, emit_result.module.init.entry_code_id);
    expect(exec.ok() && exec.value.is_null(), "print() should return null");
  }
  expect(stdout_buffer->to_string() == "\n",
         "print() should write one newline");

  emit_result = emit_ok("print(\"a\", \"b\")\n");
  stdout_buffer = sputnik::runtime::RuntimeTextWriter::buffer();
  {
    sputnik::runtime::RuntimeOutputScope scope(stdout_buffer, {});
    const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
        emit_result.module, emit_result.module.init.entry_code_id);
    expect(exec.ok() && exec.value.is_null(),
           "multi-value print should return null");
  }
  expect(stdout_buffer->to_string() == "a\nb\n",
         "multi-value print should write each argument on its own line");

  emit_result = emit_ok("p()\n");
  stdout_buffer = sputnik::runtime::RuntimeTextWriter::buffer();
  {
    sputnik::runtime::RuntimeOutputScope scope(stdout_buffer, {});
    const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
        emit_result.module, emit_result.module.init.entry_code_id);
    expect(exec.ok() && exec.value.is_null(), "p() should return null");
  }
  expect(stdout_buffer->to_string().empty(), "p() should write nothing");

  emit_result = emit_ok("p(1, 2)\n");
  stdout_buffer = sputnik::runtime::RuntimeTextWriter::buffer();
  {
    sputnik::runtime::RuntimeOutputScope scope(stdout_buffer, {});
    const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
        emit_result.module, emit_result.module.init.entry_code_id);
    expect(exec.ok() && exec.value.is_tuple(),
           "multi-value p should return tuple");
    expect(exec.value.as_tuple()->items.size() == 2,
           "multi-value p tuple shape");
  }
  expect(stdout_buffer->to_string() == "1\n2\n",
         "multi-value p should write each argument on its own line");

  emit_result = emit_ok("buffer = io.Buffer.new()\n"
                        "p(\"x\", to: buffer)\n"
                        "buffer.to_str()\n");
  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "explicit buffer sink execution failed");
  expect(string_value_text_or_die(exec.value, emit_result.module, exec) ==
             "\"x\"\n",
         "explicit buffer sink should receive p output");

  emit_result = emit_ok("buffer = io.Buffer.new()\n"
                        "io.with_output(stdout: buffer): print \"x\"\n"
                        "io.with_output(stdout: buffer): p \"y\"\n"
                        "buffer.to_str()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "dynamic output scope execution failed");
  expect(string_value_text_or_die(exec.value, emit_result.module, exec) ==
             "x\n\"y\"\n",
         "io.with_output should rebind logical stdout");

  emit_result = emit_ok("buffer = io.Buffer.new()\n"
                        "try:\n"
                        "  io.with_output(stdout: buffer):\n"
                        "    print \"before\"\n"
                        "    raise ValueError(\"scoped\")\n"
                        "  \"no error\"\n"
                        "rescue ValueError |e|:\n"
                        "  \"#{e.message()}:#{buffer.to_str()}\"\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "dynamic output scope rescue execution failed");
  expect(string_value_text_or_die(exec.value, emit_result.module, exec) ==
             "scoped:before\n",
         "io.with_output block exception should rescue outside scope");

  emit_result = emit_ok("buffer = io.Buffer.new()\n"
                        "handle = io.with_output(stdout: buffer): "
                        "task.spawn: print \"async\"\n"
                        "handle.wait()\n"
                        "buffer.to_str()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "task output inheritance execution failed");
  expect(string_value_text_or_die(exec.value, emit_result.module, exec) ==
             "async\n",
         "task.spawn should inherit logical stdout");

  emit_result = emit_ok("Kernel.p(\"warning\", to: io.stderr())\n");
  std::shared_ptr<sputnik::runtime::RuntimeTextWriter> stderr_buffer =
      sputnik::runtime::RuntimeTextWriter::buffer();
  {
    sputnik::runtime::RuntimeOutputScope scope({}, stderr_buffer);
    exec = sputnik::runtime::execute_code(emit_result.module,
                                        emit_result.module.init.entry_code_id);
    expect(exec.ok() && exec.value.is_string(),
           "explicit stderr p should return argument");
  }
  expect(stderr_buffer->to_string() == "\"warning\"\n",
         "explicit stderr sink should use current logical stderr");

  emit_result = emit_ok("buffer = io.Buffer.new()\n"
                        "buffer.close()\n"
                        "print(\"x\", to: buffer)\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "ClosedResourceError",
         "closed text writer should raise ClosedResourceError");

  emit_result = emit_ok("p(\"x\", to: 123)\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "TypeError",
         "invalid output sink should raise TypeError");

  emit_result = emit_ok("[Sputnik.stringify(\"hello\", mode: :inspect), "
                        "Sputnik.stringify([1, 2], mode: :pretty, "
                        "max_items: 1)]\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok() && exec.value.is_list(),
         "Sputnik.stringify inspect/pretty execution failed");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.as_list();
  expect(values != nullptr && values->items.size() == 2,
         "stringify result shape");
  expect(string_value_text_or_die(values->items[0], emit_result.module, exec) ==
             "\"hello\"",
         "inspect stringify should quote strings");
  expect(string_value_text_or_die(values->items[1], emit_result.module, exec)
                 .find("... 1 more") != std::string::npos,
         "pretty stringify should honor max_items");
}

void test_runtime_text_output_atomicity() {
  using sputnik::runtime::RuntimeOutputScope;
  using sputnik::runtime::RuntimeTextWriter;
  struct Case {
    std::string source;
    std::vector<std::string> output;
  };
  const std::vector<Case> cases = {
      {"print(\"hello\")\n", {"hello\n"}},
      {"print(\"left\", \"right\")\n", {"left\nright\n"}},
      {"print(\"a\\nb\")\n", {"a\nb\n"}},
      {"print(\"\")\nprint()\n", {"\n", "\n"}},
      {"p(\"debug\", 2)\n", {"\"debug\"\n2\n"}},
      {"pp([1, 2])\n", {"[\n  1,\n  2,\n]\n"}},
      {"p()\npp()\n", {}},
      {"printer = &print\nprinter(\"callable\")\n", {"callable\n"}},
      {"print(\"explicit\", to: io.stdout())\n", {"explicit\n"}},
      {"io.stdout().write_line(\"writer\")\n"
       "io.stdout().write_line()\n", {"writer\n", "\n"}},
  };
  for (const auto &test : cases) {
    const auto emitted = emit_ok(test.source);
    const auto writer = RuntimeTextWriter::cell_stream("stdout");
    RuntimeOutputScope scope(writer, {});
    const auto exec = sputnik::runtime::execute_code(
        emitted.module, emitted.module.init.entry_code_id);
    expect(exec.ok(), "atomic output execution failed: " + test.source);
    const auto events = writer->events();
    expect(events.size() == test.output.size(),
           "each output call must publish one event: " + test.source);
    for (std::size_t i = 0; i < events.size(); ++i) {
      expect(events[i].stream == "stdout" && events[i].text == test.output[i],
             "output event must contain the entire call: " + test.source);
    }
  }

  // Share the actual writer between native threads and task executions.
  const auto writer = RuntimeTextWriter::cell_stream("stdout");
  constexpr int count = 64;
  std::vector<std::thread> threads;
  std::vector<std::string> expected;
  for (int worker = 0; worker < 4; ++worker) {
    const auto line = "worker-" + std::to_string(worker);
    for (int i = 0; i < count; ++i) expected.push_back(line + '\n');
    threads.emplace_back([writer, line] {
      for (int i = 0; i < count; ++i)
        expect(writer->write_line(line).ok, "concurrent line write failed");
    });
  }
  const auto emitted = emit_ok("import task\n"
      "handles = (0...4).map |worker|:\n"
      "  task.spawn:\n"
      "    64.times |i|: print(\"task #{worker}:#{i}\", \"end\")\n"
      "handles.each |handle|: handle.wait()\n");
  {
    RuntimeOutputScope scope(writer, {});
    const auto exec = sputnik::runtime::execute_code(
        emitted.module, emitted.module.init.entry_code_id);
    expect(exec.ok(), "concurrent task printing failed");
  }
  for (auto &thread : threads) thread.join();
  for (int worker = 0; worker < 4; ++worker)
    for (int i = 0; i < count; ++i)
      expected.push_back("task " + std::to_string(worker) + ':' +
                         std::to_string(i) + "\nend\n");
  std::vector<std::string> actual;
  for (const auto &event : writer->events()) actual.push_back(event.text);
  std::sort(actual.begin(), actual.end());
  std::sort(expected.begin(), expected.end());
  expect(actual == expected,
         "concurrent output must retain complete calls without interleaving");
}

void test_runtime_logger_source_surface_and_annotations() {
  sputnik::bytecode::EmitResult emit_result = emit_ok(
      "import task\n"
      "buffer = io.Buffer.new()\n"
      "color_buffer = io.Buffer.new()\n"
      "logger = io.Logger.new(to: buffer, level: :debug, color: false)\n"
      "logger.info(\"ready\")\n"
      "task.with_annotation(\"loader\"): logger.warn(\"slow\")\n"
      "logger.warning(\"again\")\n"
      "logger.debug(\"detail\")\n"
      "logger.log(:fatal, \"boom\")\n"
      "logger.flush()\n"
      "color_logger = io.Logger.new(to: color_buffer, level: :error, "
      "color: true)\n"
      "color_logger.debug(\"hidden\")\n"
      "color_logger.error(\"bad\")\n"
      "color_logger.flush()\n"
      "[buffer.to_str(), color_buffer.to_str()]\n");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "source-level logger execution failed");
  expect(exec.value.is_list(), "logger source result should be list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.as_list();
  expect(values != nullptr && values->items.size() == 2,
         "logger source result shape");
  const std::string plain =
      string_value_text_or_die(values->items[0], emit_result.module, exec);
  const std::string colored =
      string_value_text_or_die(values->items[1], emit_result.module, exec);

  expect(plain.find("[INFO] [thread=") != std::string::npos,
         "logger info record should include native thread id");
  expect(plain.find("[WARN] [loader thread=") != std::string::npos &&
             plain.find("slow\n") != std::string::npos,
         "logger warning should include scoped annotation and thread id");
  expect(plain.find("[WARN] [thread=") != std::string::npos &&
             plain.find("again\n") != std::string::npos,
         "logger warning alias should write unannotated record");
  expect(plain.find("[DEBUG] [thread=") != std::string::npos &&
             plain.find("detail\n") != std::string::npos,
         "logger debug should honor debug threshold");
  expect(plain.find("[FATAL] [thread=") != std::string::npos &&
             plain.find("boom\n") != std::string::npos,
         "logger fatal should be available");

  expect(colored.find("\033[31mERROR\033[0m") != std::string::npos,
         "forced color logger should emit xterm color codes");
  expect(colored.find("bad\n") != std::string::npos,
         "forced color logger should write enabled error");
  expect(colored.find("hidden") == std::string::npos,
         "logger level should filter disabled debug records");
}

void test_runtime_logger_parallel_native_threads_and_tasks() {
  const std::shared_ptr<sputnik::runtime::RuntimeTextWriter> buffer =
      sputnik::runtime::RuntimeTextWriter::buffer();
  sputnik::runtime::RuntimeLogger logger(
      buffer, sputnik::runtime::RuntimeLogLevel::Debug,
      sputnik::runtime::RuntimeLogColorMode::Never);

  constexpr int kThreads = 6;
  constexpr int kPerThread = 25;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
    threads.emplace_back([&logger, thread_index]() {
      sputnik::runtime::RuntimeTaskAnnotationScope annotation(
          "native-" + std::to_string(thread_index));
      for (int message = 0; message < kPerThread; ++message) {
        const sputnik::runtime::RuntimeTextWriteResult result =
            logger.debug("message-" + std::to_string(thread_index) + "-" +
                         std::to_string(message));
        expect(result.ok, "native thread logger call should enqueue");
      }
    });
  }
  for (std::thread &thread : threads) {
    thread.join();
  }

  sputnik::runtime::RuntimeTaskModule task(3);
  sputnik::runtime::RuntimeTaskAnnotationScope parent_annotation("task-parent");
  std::vector<sputnik::runtime::RuntimeTaskHandle> handles;
  for (int index = 0; index < 4; ++index) {
    handles.push_back(task.spawn([&logger, index]() {
      logger.info("task-message-" + std::to_string(index));
      return sputnik::runtime::Value::null();
    }));
  }
  for (const sputnik::runtime::RuntimeTaskHandle &handle : handles) {
    const sputnik::runtime::RuntimeTaskPublicResult result =
        handle.wait(std::chrono::milliseconds(1000));
    expect(result.ok, "logger task should finish");
  }

  expect(logger.flush().ok, "logger flush should succeed");
  const std::string output = buffer->to_string();
  expect(count_occurrences(output, "[DEBUG] [native-") ==
             static_cast<std::size_t>(kThreads * kPerThread),
         "logger should keep all parallel native thread records");
  expect(output.find("message-0-0\n") != std::string::npos,
         "logger should retain native thread messages");
  expect(count_occurrences(output, "task-message-") == 4 &&
             output.find("[INFO] [task-parent task=") != std::string::npos &&
             output.find(" thread=") != std::string::npos,
         "logger tasks should include annotation, task id, and thread id");
}

void test_manual_call_invokes_object_call_method() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Callable", "call", "x"};
  module.strings = {"x", "param", "local"};

  BcClass callable;
  callable.class_name_sym_id = 0;
  callable.method_range_start = 0;
  callable.method_range_count = 1;
  module.classes.push_back(callable);

  BcMethod method;
  method.selector_sym_id = 1;
  method.entry_code_id = 2;
  method.flags = 1;
  method.params.push_back({2, 0, 0});
  module.methods.push_back(method);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 3;
  caller.instructions.push_back({Opcode::Call,
                                 {{2, false},
                                  {0, false},
                                  {1, false},
                                  {1, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{2, false}}});
  caller.call_site_table.push_back({0, 0, 1, 0});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.local_layout.push_back({0, 0, 1, 2});
  body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1,
                                   {sputnik::runtime::Value::instance(instance),
                                    sputnik::runtime::Value::integer(7)});
  expect(exec.ok(), "object CALL dispatch failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 7,
         "object CALL should dispatch to call method");
}

void test_execute_emitted_send_method() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def add(x, y):\n"
                                                          "  x + y\n");
  expect(emit_result.module.methods.size() == 1, "expected add method");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.methods[0].entry_code_id,
      {sputnik::runtime::Value::integer(9), sputnik::runtime::Value::integer(4)});
  expect(exec.ok(), "add execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 13,
         "add should return summed integer");
}

void test_execute_emitted_class_matcher() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "class Base\n"
      "class Child < Base\n"
      "base = Base()\n"
      "child = Child()\n"
      "if Base === base and Base === child and Child === child and "
      "Base === Base and (Base === Child) == false and "
      "(Base === 1) == false:\n"
      "  42\n"
      "else:\n"
      "  0\n");
  expect(exec.ok(), "user class triple-eq matcher execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "user class triple-eq should match instances and subclasses");
}

void test_execute_emitted_implicit_receiver_method_call() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "class A:\n"
      "  def foo(x):\n"
      "    y = bar(x)\n"
      "    z = around(x) |v|:\n"
      "      v * 2\n"
      "    y + z\n"
      "  def bar(x):\n"
      "    x + 1\n"
      "  def around(x, &blk):\n"
      "    blk(x)\n"
      "A().foo(4)\n");
  expect(exec.ok(), "implicit receiver method call execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 13,
         "bare method calls inside methods should dispatch on the receiver");
}

void test_execute_emitted_inherited_implicit_receiver_method_call() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "class Base:\n"
      "  def render(text:, status: 200):\n"
      "    text + status.to_str\n"
      "class Child < Base:\n"
      "  def call():\n"
      "    render(text: \"ok\", status: 201)\n"
      "Child().call()\n");
  expect(exec.ok(), "inherited implicit receiver method call failed");
  expect(string_value_text_or_die(exec.value, sputnik::bytecode::BcModule{},
                                  exec) == "ok201",
         "unresolved bare call in an instance method should dispatch through "
         "the receiver ancestry");
}

void test_execute_emitted_call_line_boundaries() {
  const auto exec = execute_emitted_init(
      "def with_block(&block): block()\n"
      "def finish(value): value\n"
      "def tuple_result():\n"
      "  with_block:\n"
      "    99\n"
      "  (3, 4)\n"
      "def bare_result():\n"
      "  with_block:\n"
      "    99\n"
      "  finish 7\n"
      "tuple_result() == (3, 4) and bare_result() == 7\n");
  expect(exec.ok(), "expressions after a block must not become call arguments");
  expect(exec.value.is_bool() && exec.value.as_bool(),
         "implicit tuple and bare call results after a block");
}

void test_execute_emitted_native_type_qualified_name_collision() {
  const auto exec = execute_emitted_init(
      "from net.http import Client as HttpClient\n"
      "class Client:\n"
      "  def init(root): null\n"
      "client = HttpClient(timeout: 1.0, redirects: :off)\n"
      "matches = HttpClient === client\n"
      "client.close!\n"
      "matches\n");
  expect(exec.ok(), "qualified native type must not resolve a local class leaf");
  expect(exec.value.is_bool() && exec.value.as_bool(),
         "aliased net.http.Client retains its own identity");
}

void test_execute_emitted_exclusive_slice_end_boundary() {
  const sputnik::runtime::ExecutionResult string_slice = execute_emitted_init(
      "slot = \":name\"\n"
      "slot.slice(1...slot.length)\n");
  expect(string_slice.ok(), "exclusive string slice to length failed");
  expect(string_value_text_or_die(string_slice.value, sputnik::bytecode::BcModule{},
                                  string_slice) == "name",
         "exclusive string slice should allow end at length");

  const sputnik::runtime::ExecutionResult list_slice =
      execute_emitted_init("[1,2,3][1...3]\n");
  expect(list_slice.ok(), "exclusive list slice to count failed");
  expect_integer_list(list_slice.value, {2, 3},
                      "exclusive list slice should allow end at count");
}

void test_execute_emitted_integer_specialized_ops() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("x = 10\n"
              "y = 3\n"
              "zero = 0\n"
              "neg = zero - x\n"
              "[x + y, x - 4, x * y, x / y, x % y, neg % y, x // y, "
              "neg // y, x < y, x > 4, x <= 10, x >= y, x == 10, "
              "x != y, x <=> y, y <=> x, y <=> 3, x & y, x | y, "
              "x ^ y, x << 2, x >> 1, 2 ** 10, 2 ** -1, 2.0 ** 3]\n");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "specialized integer ops execution failed");
  expect(exec.value.is_list(), "specialized integer ops should return list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.as_list();
  expect(values != nullptr && values->items.size() == 25,
         "specialized integer ops list size");
  expect(values->items[0].is_integer() && values->items[0].as_integer() == 13,
         "IADD should add integer registers");
  expect(values->items[1].is_integer() && values->items[1].as_integer() == 6,
         "ISUBK should subtract integer constant");
  expect(values->items[2].is_integer() && values->items[2].as_integer() == 30,
         "IMUL should multiply integer registers");
  expect(values->items[3].is_integer() && values->items[3].as_integer() == 3,
         "IDIV should divide integer registers");
  expect(values->items[4].is_integer() && values->items[4].as_integer() == 1,
         "IMOD should floor-mod positive integers");
  expect(values->items[5].is_integer() && values->items[5].as_integer() == 2,
         "IMOD should floor-mod negative integers");
  expect(values->items[6].is_integer() && values->items[6].as_integer() == 3,
         "IFLOORDIV should divide positive integers");
  expect(values->items[7].is_integer() && values->items[7].as_integer() == -4,
         "IFLOORDIV should floor negative quotients");
  expect(values->items[8].is_bool() && !values->items[8].as_bool(),
         "ILT should compare integer registers");
  expect(values->items[9].is_bool() && values->items[9].as_bool(),
         "IGTK should compare integer constant");
  expect(values->items[10].is_bool() && values->items[10].as_bool(),
         "ILEK should compare integer constant");
  expect(values->items[11].is_bool() && values->items[11].as_bool(),
         "IGE should compare integer registers");
  expect(values->items[12].is_bool() && values->items[12].as_bool(),
         "IEQK should compare integer constant");
  expect(values->items[13].is_bool() && values->items[13].as_bool(),
         "INE should compare integer registers");
  expect(values->items[14].is_integer() && values->items[14].as_integer() == 1,
         "ICMP should return 1 for greater lhs");
  expect(values->items[15].is_integer() && values->items[15].as_integer() == -1,
         "ICMP should return -1 for lesser lhs");
  expect(values->items[16].is_integer() && values->items[16].as_integer() == 0,
         "ICMPK should return 0 for equal operands");
  expect(values->items[17].is_integer() && values->items[17].as_integer() == 2,
         "IBITAND should and integer registers");
  expect(values->items[18].is_integer() && values->items[18].as_integer() == 11,
         "IBITOR should or integer registers");
  expect(values->items[19].is_integer() && values->items[19].as_integer() == 9,
         "IBITXOR should xor integer registers");
  expect(values->items[20].is_integer() && values->items[20].as_integer() == 40,
         "ISHLK should shift left");
  expect(values->items[21].is_integer() && values->items[21].as_integer() == 5,
         "ISHRK should shift right");
  expect(values->items[22].is_integer() &&
             values->items[22].as_integer() == 1024,
         "Int#** should return integer for non-negative exponent");
  expect(values->items[23].is_float() && values->items[23].as_float() == 0.5,
         "Int#** should return float for negative exponent");
  expect(values->items[24].is_float() && values->items[24].as_float() == 8.0,
         "Float#** should return float");
}

void test_execute_emitted_numeric_equality_and_new_ops() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("[1 == 1.0, 1 != 1.0, 7.5 % 2, 7.5 // 2, 1 <=> 1.0, "
              "1 < 2 < 3, 3 > 2 > 1, 1 < 2 < 2, 3 > 3 > 1]\n");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "numeric equality and new ops execution failed");
  expect(exec.value.is_list(), "numeric equality result should be list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.as_list();
  expect(values != nullptr && values->items.size() == 9,
         "numeric equality list size");
  expect(values->items[0].is_bool() && values->items[0].as_bool(),
         "int and float equality should compare numeric values");
  expect(values->items[1].is_bool() && !values->items[1].as_bool(),
         "int and float inequality should compare numeric values");
  expect(values->items[2].is_float() && values->items[2].as_float() == 1.5,
         "float modulo should use floor modulo");
  expect(values->items[3].is_float() && values->items[3].as_float() == 3.0,
         "float floor division should floor quotient");
  expect(values->items[4].is_integer() && values->items[4].as_integer() == 0,
         "mixed numeric spaceship should return zero");
  expect(values->items[5].is_bool() && values->items[5].as_bool(),
         "ascending comparison chain should pass");
  expect(values->items[6].is_bool() && values->items[6].as_bool(),
         "descending comparison chain should pass");
  expect(values->items[7].is_bool() && !values->items[7].as_bool(),
         "ascending comparison chain should fail");
  expect(values->items[8].is_bool() && !values->items[8].as_bool(),
         "descending comparison chain should fail");
}

void test_execute_emitted_integer_send_fast_path_new_ops() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("def ops(x, y):\n"
              "  [x % y, x // y, x == y, x != y, x <=> y, x & y, "
              "x | y, x ^ y, x << y, x >> 1, x ** y]\n");
  expect(emit_result.module.methods.size() == 1, "expected ops method");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.methods[0].entry_code_id,
      {sputnik::runtime::Value::integer(10), sputnik::runtime::Value::integer(3)});
  expect(exec.ok(), "integer send fast path execution failed");
  expect(exec.value.is_list(), "integer send fast path should return list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.as_list();
  expect(values != nullptr && values->items.size() == 11,
         "integer send fast path list size");
  expect(values->items[0].is_integer() && values->items[0].as_integer() == 1,
         "integer SEND modulo should execute");
  expect(values->items[1].is_integer() && values->items[1].as_integer() == 3,
         "integer SEND floor division should execute");
  expect(values->items[2].is_bool() && !values->items[2].as_bool(),
         "integer SEND equality should execute");
  expect(values->items[3].is_bool() && values->items[3].as_bool(),
         "integer SEND inequality should execute");
  expect(values->items[4].is_integer() && values->items[4].as_integer() == 1,
         "integer SEND spaceship should execute");
  expect(values->items[5].is_integer() && values->items[5].as_integer() == 2,
         "integer SEND bit and should execute");
  expect(values->items[6].is_integer() && values->items[6].as_integer() == 11,
         "integer SEND bit or should execute");
  expect(values->items[7].is_integer() && values->items[7].as_integer() == 9,
         "integer SEND xor should execute");
  expect(values->items[8].is_integer() && values->items[8].as_integer() == 80,
         "integer SEND left shift should execute");
  expect(values->items[9].is_integer() && values->items[9].as_integer() == 5,
         "integer SEND right shift should execute");
  expect(values->items[10].is_integer() &&
             values->items[10].as_integer() == 1000,
         "integer SEND power should execute");
}

void test_runtime_integer_sidecar_result_returns_materialized_value() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.format_version = {1, 0};
  module.language_version = {1, 0};
  const std::uint32_t ten_id = append_integer_const(&module, 10);
  const std::uint32_t thirty_two_id = append_integer_const(&module, 32);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Module;
  code.reg_count = 3;
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {ten_id, false}}});
  code.instructions.push_back(
      {Opcode::LoadK, {{1, false}, {thirty_two_id, false}}});
  code.instructions.push_back(
      {Opcode::IAdd, {{2, false}, {0, false}, {1, false}}});
  code.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects.push_back(code);

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1);
  expect(exec.ok(), "integer sidecar return should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "integer sidecar result is materialized on return");
}

void test_runtime_integer_sidecar_materializes_completed_local() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.format_version = {1, 0};
  module.language_version = {1, 0};
  module.strings = {"total"};
  const std::uint32_t one_id = append_integer_const(&module, 1);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Module;
  code.reg_count = 1;
  code.local_layout.push_back({0, 0, 0, 0});
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {one_id, false}}});
  code.instructions.push_back(
      {Opcode::IAddK, {{0, false}, {0, false}, {one_id, false}}});
  code.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects.push_back(code);

  sputnik::runtime::RuntimeWorld world(module);
  const sputnik::runtime::ExecutionResult exec = world.execute(code.code_id);
  expect(exec.ok(), "integer sidecar completed local should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "integer sidecar completed local returns updated value");

  const sputnik::runtime::ExecutionLocal *total_local =
      execution_local_by_name(exec, "total");
  expect(total_local != nullptr, "integer sidecar local appears in locals");
  expect(total_local->initialized, "integer sidecar local is initialized");
  expect(total_local->value.is_integer() &&
             total_local->value.as_integer() == 2,
         "integer sidecar completed local is materialized");
}

void test_execute_emitted_compare_method() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def choose(x):\n"
                                                          "  if x > 0:\n"
                                                          "    x\n"
                                                          "  else:\n"
                                                          "    0\n");
  expect(emit_result.module.methods.size() == 1, "expected choose method");
  const std::uint32_t code_id = emit_result.module.methods[0].entry_code_id;

  const sputnik::runtime::ExecutionResult positive = sputnik::runtime::execute_code(
      emit_result.module, code_id, {sputnik::runtime::Value::integer(3)});
  expect(positive.ok(), "choose(3) execution failed");
  expect(positive.value.is_integer() && positive.value.as_integer() == 3,
         "choose(3) should return input");

  const sputnik::runtime::ExecutionResult negative = sputnik::runtime::execute_code(
      emit_result.module, code_id, {sputnik::runtime::Value::integer(-2)});
  expect(negative.ok(), "choose(-2) execution failed");
  expect(negative.value.is_integer() && negative.value.as_integer() == 0,
         "choose(-2) should return zero");
}

void test_execute_emitted_default_method() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Config:\n"
              "  class_method def build(x, y = x + 1):\n"
              "    y\n"
              "\n"
              "def probe():\n"
              "  Config.build(7)\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "defaulted probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "defaulted method execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 8,
         "default thunk should materialize y = x + 1");
}

void test_execute_emitted_keyword_method() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Config:\n"
              "  class_method def build(x, α:, β: 2):\n"
              "    x + α + β\n"
              "\n"
              "def probe():\n"
              "  Config.build(4, α: 5)\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "keyword probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "keyword method execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 11,
         "keyword shaping should bind α and materialize β default");
}

void test_keyword_binding_plan_tracks_shape_and_values() {
  const auto emitted = emit_ok(
      "def pack(x, alpha: x + 1, beta: 2): [x, alpha, beta]\n"
      "def route(x, options): pack(x, **options)\n"
      "def probe():\n"
      "  first = route(7, {alpha: 1, beta: 2})\n"
      "  warm = route(8, {alpha: null, beta: 3})\n"
      "  reversed = route(9, {beta: 4, alpha: 5})\n"
      "  fallback = route(10, {beta: 6})\n"
      "  last = route(12, {beta: 7, alpha: 8})\n"
      "  first == [7, 1, 2] and warm == [8, null, 3] and "
      "reversed == [9, 5, 4] and fallback == [10, 11, 6] and "
      "last == [12, 8, 7]\n"
      "def invalid():\n"
      "  route(7, {alpha: 1, beta: 2})\n"
      "  route(11, {alpha: 8, unknown: 9})\n");
  const auto *probe = method_by_name(emitted.module, "probe");
  expect(probe != nullptr, "keyword plan probe method exists");
  const auto result =
      sputnik::runtime::execute_code(emitted.module, probe->entry_code_id);
  expect(result.ok() && result.value.is_bool() && result.value.as_bool(),
         "a warm keyword call binds fresh values, tracks order, and preserves defaults");
  const auto *invalid = method_by_name(emitted.module, "invalid");
  expect(invalid != nullptr, "invalid keyword probe method exists");
  const auto rejected =
      sputnik::runtime::execute_code(emitted.module, invalid->entry_code_id);
  expect(!rejected.ok() && rejected.fault->error_name == "TypeError" &&
             rejected.fault->message == "unknown keyword argument",
         "a warm keyword call preserves the unknown keyword diagnostic");
}

void test_execute_emitted_block_send() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Config:\n"
              "  class_method def build(x):\n"
              "    x\n"
              "\n"
              "def probe():\n"
              "  Config.build(4): 9\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "probe");
  expect(method != nullptr, "block send probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id);
  expect(exec.ok(), "block send execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 4,
         "user-defined SEND should accept forwarded block");
}

void test_execute_emitted_properties() {
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("counter = 0\n"
              "prop next_value:\n"
              "  counter = counter + 1\n"
              "  counter\n"
              "next_value + next_value\n");
  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "top-level property execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 3,
         "top-level property should evaluate getter on each access");

  emit_result = emit_ok("class Point:\n"
                        "  def init(@x, @y)\n"
                        "  prop sum: @x + @y\n"
                        "Point(2, 5).sum\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "instance property execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 7,
         "instance property should return getter result");

  emit_result = emit_ok("class Build:\n"
                        "  class_prop version: 203\n"
                        "Build.version\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "class property execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 203,
         "class property should return getter result");

  emit_result = emit_ok("class Box:\n"
                        "  def init(initial): @value = initial\n"
                        "  prop value:\n"
                        "    get: @value\n"
                        "    set(v):\n"
                        "      @value = v\n"
                        "      999\n"
                        "box = Box(1)\n"
                        "assigned = (box.value = 10)\n"
                        "box.value + assigned\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "instance property setter execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 20,
         "property assignment should return rhs and update property");

  emit_result = emit_ok("class Build:\n"
                        "  class_prop version:\n"
                        "    get: @@version\n"
                        "    set(v): @@version = v\n"
                        "Build.version = 204\n"
                        "Build.version\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "class property setter execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 204,
         "class property setter should update class-side value");

  emit_result =
      emit_ok("class User:\n"
              "  def init(@email)\n"
              "  attr email\n"
              "User(\"ada@example.test\").email == \"ada@example.test\"\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "getter-only attr execution failed");
  expect(exec.value.is_bool() && exec.value.as_bool(),
         "getter-only attr should read default storage");

  emit_result = emit_ok("class Box:\n"
                        "  def init(initial): @raw_value = initial\n"
                        "  attr var value from @raw_value\n"
                        "box = Box(4)\n"
                        "assigned = (box.value = 9)\n"
                        "box.value + assigned\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "read-write attr execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 18,
         "read-write attr should use explicit storage and return rhs");

  // The first loop iteration populates the property call cache; subsequent
  // iterations exercise the guarded direct-ivar path for a generated attr
  // reader at this same call site.
  emit_result = emit_ok("class Counter:\n"
                        "  attr value from @raw_value\n"
                        "  def init(@raw_value)\n"
                        "counter = Counter(7)\n"
                        "total = 0\n"
                        "3.times:\n"
                        "  total += counter.value\n"
                        "total\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "cached attr reader execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 21,
         "cached attr reader should preserve direct ivar semantics");
}

void test_bare_nullary_member_implicit_call() {
  // RFC bare-nullary: `obj.member` performs an implicit zero-argument send
  // when `member` resolves to a syntactically nullary method.
  sputnik::bytecode::EmitResult emit_result = emit_ok("class Box:\n"
                                                    "  def value(): 1\n"
                                                    "Box().value\n");
  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "bare nullary member access execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 1,
         "bare access should implicitly call syntactically nullary def");

  emit_result = emit_ok("class Counter:\n"
                        "  attr value\n"
                        "  def init(): @value = 0\n"
                        "  def increment!(): @value += 1\n"
                        "counter = Counter()\n"
                        "counter.increment!\n"
                        "counter.value\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "bare bang nullary member execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 1,
         "bare bang access should invoke syntactically nullary def");

  emit_result = emit_ok("class Box:\n"
                        "  def value(): 1\n"
                        "Box().value() + Box().value\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "explicit and bare nullary call execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "explicit `value()` and bare `value` should both invoke nullary def");

  emit_result = emit_ok("class Build:\n"
                        "  class_method def version(): 20\n"
                        "Build.version\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "bare class-side nullary access execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 20,
         "bare class-side access should implicitly call nullary class method");
}

void test_quick_result_nullary_sends() {
  const sputnik::runtime::ExecutionResult accessors = execute_emitted_init(
      "ok = Ok(41)\n"
      "err = Err(7)\n"
      "if ok.ok?() and ok.ok? and not ok.err?() and err.err?() and "
      "err.error? and ok.value() == 41 and ok.value == 41 and "
      "err.error() == 7 and err.error == 7:\n"
      "  42\n"
      "else:\n"
      "  0\n");
  expect(accessors.ok(), "quick Result accessor execution failed");
  expect(accessors.value.is_integer() && accessors.value.as_integer() == 42,
         "quick Result accessors should preserve bare and explicit semantics");

  const sputnik::runtime::ExecutionResult value_fault =
      execute_emitted_init("Err(7).value()\n");
  expect(!value_fault.ok() && value_fault.fault.has_value() &&
             value_fault.fault->error_name == "ValueError",
         "quick Result.value on Err should preserve ValueError");

  const sputnik::runtime::ExecutionResult error_fault =
      execute_emitted_init("Ok(7).error\n");
  expect(!error_fault.ok() && error_fault.fault.has_value() &&
             error_fault.fault->error_name == "ValueError",
         "quick Result.error on Ok should preserve ValueError");

  const sputnik::runtime::ExecutionResult fallback = execute_emitted_init(
      "class ResultLike:\n"
      "  def ok?(): true\n"
      "  def value(): 20\n"
      "  def error(): 22\n"
      "probe = ResultLike()\n"
      "if probe.ok?() and probe.value() == 20 and probe.error == 22:\n"
      "  42\n"
      "else:\n"
      "  0\n");
  expect(fallback.ok(), "Result quick-send user-method fallback failed");
  expect(fallback.value.is_integer() && fallback.value.as_integer() == 42,
         "Result selector quickening must retain ordinary method dispatch");
}

void test_bare_non_nullary_member_rejected() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Box:\n"
              "  def format(mode): mode\n"
              "Box().format\n");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "ArgumentError",
         "bare access to method requiring arguments should raise ArgumentError");
}

void test_unary_rest_forwarding() {
  const auto result = execute_emitted_init(R"SPU(
class Layer:
  def call!(*args, **options): forward!(*args, **options)
  def forward!(*args, **options): forward(*args, **options)
  def forward(*args, **options): (args, options)
class Override < Layer:
  def forward!(x): x + 1
class Broken < Layer:
  def forward(x): raise ValueError("from target")
layer = Layer()
first = layer.call!(null)
many = layer.call!(3, 4, flag: true)
empty = layer.call!()
f = |x|: x + 10
sent = layer.call!((&f))
got = sent[0][0]
raised = false
try:
  Broken().call!(1)
rescue ValueError:
  raised = true
unary_ok = first[0].count == 1 and first[0][0] == null and first[1].empty?
other_ok = many[0] == (3, 4) and many[1][:flag] and empty[0].empty?
unary_ok and other_ok and got(5) == 15 and Override().call!(6) == 7 and raised and layer.call!(9)[0][0] == 9
)SPU");
  expect(result.ok() && result.value.is_bool() && result.value.as_bool(),
         "rest forwarding preserves payloads, dispatch, keyword packs and unwind");
}

void test_guarded_unary_rest_forwarding() {
  const auto result = execute_emitted_init(R"SPU(
class Layer:
  def init():
    @checks = 0
    @calls = 0
    @reject = false
  def reject!(): @reject = true
  def stateful?():
    @checks += 1
    @reject
  def checks(): @checks
  def calls(): @calls
  def call(*args, **options):
    if stateful?:
      raise ValueError("rejected")
    forward(*args, **options)
  def forward(*args, **options):
    @calls += 1
    (args, options)
class Override < Layer:
  def forward(x): x + 1
class UsesPack < Layer:
  def call(*args, **options):
    if args[0] == 42:
      raise ValueError("observed args")
    forward(*args, **options)
layer = Layer()
one = layer(null)
more = layer(3, 4, flag: true)
kw = layer(9, flag: true)
empty = layer()
layer.reject!
failed = false
observed = false
try:
  layer(1)
rescue ValueError:
  failed = true
try:
  UsesPack()(42)
rescue ValueError:
  observed = true
one[0] == (null,) and one[1].empty? and more[0] == (3, 4) and more[1][:flag] and kw[0] == (9,) and kw[1][:flag] and empty[0].empty? and failed and observed and layer.checks == 5 and layer.calls == 4 and Override()(41) == 42
)SPU");
  expect(result.ok() && result.value.is_bool() && result.value.as_bool(),
         "guarded rest forwarding preserves guard effects, rejection, dispatch and fallback");
}

void test_bare_default_and_rest_member_calls() {
  const auto captured_literals = execute_emitted_init(
      "bias = 35\n"
      "def helper(x): x + bias\n"
      "def captured(value: 7): helper(value)\n"
      "def evaluated(value: helper(7)): value\n"
      "def fresh_captured(xs: []):\n"
      "  xs.push!(helper(7))\n"
      "  xs\n"
      "[captured(), captured(value: 8), fresh_captured(), fresh_captured(), evaluated()]\n");
  expect(captured_literals.ok() && captured_literals.value.is_list(),
         "literal defaults with inherited unused captures should execute");
  const auto &captured_values = captured_literals.value.as_list()->items;
  expect(captured_values[0].as_integer() == 42 &&
             captured_values[1].as_integer() == 43 &&
             captured_values[2].as_list()->items.size() == 1U &&
             captured_values[3].as_list()->items.size() == 1U &&
             captured_values[2].as_list() != captured_values[3].as_list() &&
             captured_values[4].as_integer() == 42,
         "unused default captures preserve body bindings and fresh mutable defaults");
  const auto literals = execute_emitted_init(
      "class Box:\n"
      "  def values(a = null, b: false, c: 7, d: 0.125, e: :yes, f: \"same\"):\n"
      "    [a, b, c, d, e, f]\n"
      "  def fresh(xs = []):\n"
      "    xs.push!(1)\n"
      "    xs\n"
      "box = Box()\n"
      "[box.values == [null, false, 7, 0.125, :yes, \"same\"] and "
      "box.values() == [null, false, 7, 0.125, :yes, \"same\"], "
      "box.fresh, box.fresh]\n");
  expect(literals.ok() && literals.value.is_list(),
         "literal and allocating default arguments should execute");
  const auto &literal_values = literals.value.as_list()->items;
  expect(literal_values[0].as_bool() &&
             literal_values[1].as_list()->items.size() == 1U &&
             literal_values[2].as_list()->items.size() == 1U,
         "literal defaults agree with explicit calls and mutable defaults stay fresh");

  const auto exec = execute_emitted_init(
      "class Base:\n"
      "  def value(x = 20, scale: 2): x * scale\n"
      "  def increment!(amount: 1): @count += amount\n"
      "  def rest(*xs, **kw, &block): xs.count + kw.count + (if block == null then 1 else 0)\n"
      "class Box < Base:\n"
      "  attr count\n"
      "  def init(): @count = 0\n"
      "  def via_self(): value\n"
      "  class_method def answer(value: 42): value\n"
      "box = Box()\n"
      "values = []\n"
      "8.times:\n"
      "  box.increment!\n"
      "  values.push!(box.value)\n"
      "[values.sum, box.via_self, Box.answer, box.rest, box.count, box.?.value]\n");
  expect(exec.ok(), "bare defaults/rest/block calls should execute");
  expect(exec.value.is_list(), "bare default calls return test values");
  const auto &values = exec.value.as_list()->items;
  expect(values.size() == 6 && values[0].as_integer() == 320 &&
             values[1].as_integer() == 40 && values[2].as_integer() == 42 &&
             values[3].as_integer() == 1 && values[4].as_integer() == 8 &&
             values[5].as_integer() == 40,
         "bare defaults and cached sends bind the same values as explicit calls");

  const auto defaults = execute_emitted_init(
      "class Counter:\n"
      "  attr count\n"
      "  def init(): @count = 0\n"
      "  def tick!():\n"
      "    @count += 1\n"
      "    @count\n"
      "  def value(x = tick!, y: x + 1): x + y\n"
      "  def rest_defaults(x = 1, *xs, y = 2): x + xs.count + y\n"
      "counter = Counter()\n"
      "a = counter.value\n"
      "b = counter.value()\n"
      "[a, b, counter.count, counter.rest_defaults]\n");
  expect(defaults.ok() && defaults.value.is_list(),
         "bare defaults with effects and dependencies should execute");
  const auto &bound = defaults.value.as_list()->items;
  expect(bound[0].as_integer() == 3 && bound[1].as_integer() == 5 &&
             bound[2].as_integer() == 2 && bound[3].as_integer() == 3,
         "defaults evaluate exactly once per invocation, in parameter order");

  for (const auto &signature : {"required:", "x = 1, required:",
                                "*xs, required", "&required:"}) {
    const auto missing = execute_emitted_init(
        std::string("class Box:\n  def value(") + signature +
        "): 42\nBox().value\n");
    expect(!missing.ok() && missing.fault.has_value() &&
               missing.fault->error_name == "ArgumentError",
           "bare methods must still reject required keyword/rest-tail/callable parameters");
  }
}

void test_bare_local_identifier_reads_or_invokes() {
  const auto exec = execute_emitted_init(
      "def read_local(value):\n"
      "  value\n"
      "\n"
      "def answer(n = 42):\n"
      "  n\n"
      "\n"
      "read_local(null) == null and read_local((&answer)) == 42 "
      "and read_local(7) == 7\n");
  expect(exec.ok() && exec.value.is_bool() && exec.value.as_bool(),
         "a bare local site should read plain values and invoke a closure "
         "with default arguments");
}

void test_implicit_self_bare_identifier_dispatch() {
  sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "class Base:\n"
      "  def params(): 41\n"
      "class Child < Base:\n"
      "  def action(): params + 1\n"
      "Child().action()\n");
  expect(exec.ok(), "inherited implicit-self bare identifier failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "bare identifier should dynamically dispatch to inherited nullary "
         "method");

  exec = execute_emitted_init(
      "mixin RequestAccess:\n"
      "  def request(): 40\n"
      "class Controller:\n"
      "  include RequestAccess\n"
      "  def action(): request + 2\n"
      "Controller().action()\n");
  expect(exec.ok(), "included implicit-self bare identifier failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "bare identifier should dispatch through included mixin");

  exec = execute_emitted_init(
      "class Base:\n"
      "  def params(): 41\n"
      "class Child < Base:\n"
      "  def action():\n"
      "    params = 7\n"
      "    params\n"
      "Child().action()\n");
  expect(exec.ok(), "lexically shadowed implicit-self member failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 7,
         "lexical local must win over implicit self member");

  exec = execute_emitted_init(
      "class Base:\n"
      "  def params(value): value\n"
      "class Child < Base:\n"
      "  def action(): params\n"
      "Child().action()\n");
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "ArgumentError",
         "implicit-self bare identifier must reject non-nullary method");
}

void test_property_called_as_method_rejected() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("class Box:\n"
                                                          "  prop value: 7\n"
                                                          "Box().value()\n");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "TypeError",
         "explicit call punctuation on a property should raise TypeError");
}

void test_dot_call_invokes_member_result() {
  // `obj.member.()` reads/implicitly-sends the member, then calls the
  // resulting callable value through the generic callable protocol.
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Adder:\n"
              "  def call(x): x + 1\n"
              "class Factory:\n"
              "  prop provider: Adder()\n"
              "Factory().provider.(41)\n");
  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "dot-call on property value execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "`.()` should call the callable returned by a property");

  emit_result = emit_ok("class Answer:\n"
                        "  def call(): 43\n"
                        "class Factory:\n"
                        "  def provider(): Answer()\n"
                        "Factory().provider.()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(exec.ok(), "dot-call on nullary def result execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 43,
         "`.()` should call the callable returned by implicit nullary send");

  emit_result = emit_ok("x = 10\n"
                        "x.()\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "TypeError",
         "`.()` on a non-callable value should raise TypeError");
}

void test_property_access_errors() {
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("class User:\n"
              "  prop password:\n"
              "    set(value): @password_hash = value\n"
              "user = User()\n"
              "user.password\n");
  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "WriteOnlyPropertyError",
         "read from write-only property should raise WriteOnlyPropertyError");

  emit_result = emit_ok("class Box:\n"
                        "  prop id: 5\n"
                        "box = Box()\n"
                        "box.id = 10\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "ReadOnlyPropertyError",
         "assignment to read-only property should raise "
         "ReadOnlyPropertyError");
}

void test_property_arm_is_non_suspendable() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Clock:\n"
              "  prop lazy_time:\n"
              "    task.sleep 0.01\n"
              "    42\n"
              "Clock().lazy_time\n");
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "EffectViolationError",
         "suspension inside property getter should raise "
         "EffectViolationError");
}

void test_kwargs_spread_requires_property() {
  sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Sink:\n"
              "  class_method def show(mode: 0): mode\n"
              "class Options:\n"
              "  prop kwargs: {mode: 5}\n"
              "Sink.show(**Options())\n");
  sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "kwargs property spread execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 5,
         "object with readable `kwargs` property should spread keywords");

  emit_result = emit_ok("class Sink:\n"
                        "  class_method def show(mode: 0): mode\n"
                        "class Options:\n"
                        "  def kwargs(): {mode: 5}\n"
                        "Sink.show(**Options())\n");
  exec = sputnik::runtime::execute_code(emit_result.module,
                                      emit_result.module.init.entry_code_id);
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "TypeError" &&
             exec.fault->message.find("declare `prop kwargs`") !=
                 std::string::npos,
         "nullary def kwargs() must not participate in keyword spread and "
         "should hint at `prop kwargs`");
}

void test_manual_dynamic_send() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"+"};

  Constant plus;
  plus.kind = ConstantKind::SymbolRef;
  plus.ref_id = 0;
  module.const_pool.push_back(plus);

  Constant two;
  two.kind = ConstantKind::Integer;
  two.int_value = 2;
  module.const_pool.push_back(two);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 4;
  code.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  code.instructions.push_back({Opcode::LoadK, {{2, false}, {1, false}}});
  code.instructions.push_back({Opcode::SendDyn,
                               {{3, false},
                                {0, false},
                                {1, false},
                                {1, false},
                                {2, false},
                                {0, false},
                                {-1, true},
                                {0, false}}});
  code.instructions.push_back({Opcode::Return, {{3, false}}});
  module.code_objects.push_back(code);

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::integer(8)});
  expect(exec.ok(), "dynamic send execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 10,
         "dynamic send should dispatch by symbol selector");
}

const sputnik::bytecode::BcMethod *
method_by_name(const sputnik::bytecode::BcModule &module,
               const std::string &name) {
  for (const sputnik::bytecode::BcMethod &method : module.methods) {
    if (method.selector_sym_id < module.symbols.size() &&
        module.symbols[method.selector_sym_id] == name) {
      return &method;
    }
  }
  return nullptr;
}

std::uint32_t symbol_id_or_die(const sputnik::bytecode::BcModule &module,
                               const std::string &name) {
  for (std::uint32_t i = 0; i < module.symbols.size(); ++i) {
    if (module.symbols[i] == name) {
      return i;
    }
  }
  std::cerr << "vm test failed: missing symbol " << name << "\n";
  std::exit(1);
}

std::uint32_t ensure_symbol_id(sputnik::bytecode::BcModule *module,
                               const std::string &name) {
  for (std::uint32_t i = 0; i < module->symbols.size(); ++i) {
    if (module->symbols[i] == name) {
      return i;
    }
  }
  module->symbols.push_back(name);
  return static_cast<std::uint32_t>(module->symbols.size() - 1U);
}

std::uint32_t append_string(sputnik::bytecode::BcModule *module,
                            const std::string &value) {
  for (std::uint32_t i = 0; i < module->strings.size(); ++i) {
    if (module->strings[i] == value) {
      return i;
    }
  }
  module->strings.push_back(value);
  return static_cast<std::uint32_t>(module->strings.size() - 1U);
}

std::uint32_t append_path_const(sputnik::bytecode::BcModule *module,
                                std::initializer_list<std::uint32_t> items) {
  sputnik::bytecode::Constant path;
  path.kind = sputnik::bytecode::ConstantKind::Path;
  path.items = items;
  module->const_pool.push_back(path);
  return static_cast<std::uint32_t>(module->const_pool.size() - 1U);
}

std::uint32_t append_integer_const(sputnik::bytecode::BcModule *module,
                                   std::int64_t value) {
  sputnik::bytecode::Constant constant;
  constant.kind = sputnik::bytecode::ConstantKind::Integer;
  constant.int_value = value;
  module->const_pool.push_back(constant);
  return static_cast<std::uint32_t>(module->const_pool.size() - 1U);
}

std::uint32_t append_float_const(sputnik::bytecode::BcModule *module,
                                 double value) {
  sputnik::bytecode::Constant constant;
  constant.kind = sputnik::bytecode::ConstantKind::Float;
  constant.float_value = value;
  module->const_pool.push_back(constant);
  return static_cast<std::uint32_t>(module->const_pool.size() - 1U);
}

std::string
string_value_text_or_die(const sputnik::runtime::Value &value,
                         const sputnik::bytecode::BcModule &module,
                         const sputnik::runtime::ExecutionResult &result) {
  expect(value.is_string(), "expected Str value");
  if (value.is_heap_string()) {
    const std::shared_ptr<sputnik::runtime::RuntimeHeapStringValue> string =
        value.as_heap_string();
    expect(string != nullptr, "heap Str value should be present");
    return string->text;
  }
  const std::uint32_t string_id = value.as_string().string_id;
  const std::vector<std::string> &strings =
      result.runtime_strings.empty() ? module.strings : result.runtime_strings;
  expect(string_id < strings.size(), "string id should be in runtime table");
  return strings[string_id];
}

sputnik::bytecode::Instruction
send_instr(std::uint32_t dst, std::uint32_t recv, std::uint32_t selector,
           const std::vector<std::uint32_t> &arg_regs, std::int64_t block_reg,
           std::uint32_t site_id);

sputnik::pkg::PackageArtifact
make_reload_artifact(const sputnik::bytecode::BcModule &module,
                     const std::string &version = "0.1.0") {
  sputnik::pkg::PackageArtifact artifact;
  artifact.manifest.name = "reload.pkg";
  artifact.manifest.version = version;
  artifact.manifest.root_module = "reload.core";
  artifact.manifest.modules.push_back({"reload.core", "src/core.s"});

  sputnik::pkg::PackageModuleBlob blob;
  blob.name = "reload.core";
  blob.path = "src/core.s";
  blob.bytes = sputnik::bytecode::serialize_module(module);
  artifact.modules.push_back(std::move(blob));
  return artifact;
}

sputnik::bytecode::BcModule make_reload_module(std::int64_t value,
                                             bool export_class = true,
                                             bool method_has_param = false) {
  using namespace sputnik::bytecode;

  BcModule module;
  module.format_version = {1, 0};
  module.language_version = {1, 0};
  const std::uint32_t box_id = ensure_symbol_id(&module, "Box");
  const std::uint32_t value_id = ensure_symbol_id(&module, "value");
  const std::uint32_t x_symbol_id = ensure_symbol_id(&module, "x");
  const std::uint32_t class_kind_id = append_string(&module, "class");
  const std::uint32_t x_string_id = append_string(&module, "x");
  const std::uint32_t param_role_id = append_string(&module, "param");
  const std::uint32_t local_kind_id = append_string(&module, "local");
  const std::uint32_t empty_signature_id = append_path_const(&module, {});
  const std::uint32_t integer_id = append_integer_const(&module, value);

  BcClass box;
  box.class_name_sym_id = box_id;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod method;
  method.selector_sym_id = value_id;
  method.owner_dispatch_ref = 0;
  method.signature_blob_id = empty_signature_id;
  method.entry_code_id = 2;
  method.flags = 1;
  if (method_has_param) {
    method.params.push_back({x_symbol_id, x_string_id, 0});
  }
  module.methods.push_back(method);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.local_layout.push_back({0, x_string_id, param_role_id, local_kind_id});
  caller.instructions.push_back(send_instr(1, 0, value_id, {}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{1, false}}});
  caller.call_site_table.push_back({0, 0, value_id, 0});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {integer_id, false}}});
  body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body};

  if (export_class) {
    module.exports.push_back({box_id, class_kind_id, 0, 1, false, 0});
  }
  return module;
}

sputnik::runtime::Value make_closure_value(std::uint32_t code_id) {
  auto closure = sputnik::runtime::make_intrusive<sputnik::runtime::ClosureValue>();
  closure->header.kind = sputnik::runtime::HeapObjectKind::Closure;
  closure->code_id = code_id;
  return sputnik::runtime::Value::closure(std::move(closure));
}

sputnik::bytecode::Instruction
send_instr(std::uint32_t dst, std::uint32_t recv, std::uint32_t selector,
           const std::vector<std::uint32_t> &arg_regs = {},
           std::int64_t block_reg = -1, std::uint32_t site_id = 0) {
  sputnik::bytecode::Instruction insn;
  insn.opcode = sputnik::bytecode::Opcode::Send;
  insn.operands.push_back({dst, false});
  insn.operands.push_back({recv, false});
  insn.operands.push_back({selector, false});
  insn.operands.push_back({static_cast<std::int64_t>(arg_regs.size()), false});
  for (std::uint32_t reg : arg_regs) {
    insn.operands.push_back({reg, false});
  }
  insn.operands.push_back({0, false});
  insn.operands.push_back({block_reg, block_reg < 0});
  insn.operands.push_back({site_id, false});
  return insn;
}

sputnik::bytecode::Instruction send_kw_instr(
    std::uint32_t dst, std::uint32_t recv, std::uint32_t selector,
    const std::vector<std::uint32_t> &arg_regs,
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> &kw_regs,
    std::int64_t block_reg = -1, std::uint32_t site_id = 0) {
  sputnik::bytecode::Instruction insn;
  insn.opcode = sputnik::bytecode::Opcode::Send;
  insn.operands.push_back({dst, false});
  insn.operands.push_back({recv, false});
  insn.operands.push_back({selector, false});
  insn.operands.push_back({static_cast<std::int64_t>(arg_regs.size()), false});
  for (std::uint32_t reg : arg_regs) {
    insn.operands.push_back({reg, false});
  }
  insn.operands.push_back({static_cast<std::int64_t>(kw_regs.size()), false});
  for (const auto &[symbol_id, reg] : kw_regs) {
    insn.operands.push_back({symbol_id, false});
    insn.operands.push_back({reg, false});
  }
  insn.operands.push_back({block_reg, block_reg < 0});
  insn.operands.push_back({site_id, false});
  return insn;
}

void test_manual_integer_opcode_float_fallback() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.format_version = {1, 0};
  module.language_version = {1, 0};
  const std::uint32_t plus_id = ensure_symbol_id(&module, "+");
  (void)plus_id;
  const std::uint32_t lhs_id = append_float_const(&module, 1.5);
  const std::uint32_t rhs_id = append_integer_const(&module, 2);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 2;
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {lhs_id, false}}});
  code.instructions.push_back(
      {Opcode::IAddK, {{1, false}, {0, false}, {rhs_id, false}}});
  code.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects.push_back(code);

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1);
  expect(exec.ok(), "IADDK float fallback execution failed");
  expect(exec.value.is_float() && exec.value.as_float() == 3.5,
         "IADDK should fallback to Float#+ for non-integer lhs");
}

sputnik::runtime::Value make_symbol_map(
    const sputnik::bytecode::BcModule &module,
    std::initializer_list<std::pair<const char *, sputnik::runtime::Value>>
        entries) {
  std::vector<sputnik::runtime::MapEntry> map_entries;
  map_entries.reserve(entries.size());
  for (const auto &entry : entries) {
    map_entries.push_back(
        {symbol_id_or_die(module, entry.first), entry.second});
  }
  return sputnik::runtime::make_symbol_map_value(std::move(map_entries));
}

const sputnik::runtime::RuntimeArenaStats *
arena_stats_for(const sputnik::runtime::RuntimeHeapStats &stats,
                std::uint64_t worker_id) {
  for (const sputnik::runtime::RuntimeArenaStats &arena : stats.arenas) {
    if (arena.worker_id == worker_id) {
      return &arena;
    }
  }
  return nullptr;
}

void test_runtime_duplicate_keyword_values_are_read_before_duplicate_check() {
  using namespace sputnik::bytecode;

  BcModule module;
  const std::uint32_t box_id = ensure_symbol_id(&module, "Box");
  const std::uint32_t route_id = ensure_symbol_id(&module, "route");
  const std::uint32_t alpha_id = ensure_symbol_id(&module, "α");
  const std::uint32_t alpha_string_id = append_string(&module, "α");
  append_path_const(&module, {});
  const std::uint32_t five_id = append_integer_const(&module, 5);

  BcClass box;
  box.class_name_sym_id = box_id;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod route;
  route.selector_sym_id = route_id;
  route.owner_dispatch_ref = 0;
  route.entry_code_id = 2;
  route.flags = 1;
  route.params.push_back({alpha_id, alpha_string_id, kMethodParamFlagKeyword});
  module.methods.push_back(route);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 3;
  caller.instructions.push_back(
      {Opcode::LoadK, {{1, false}, {five_id, false}}});
  caller.instructions.push_back(
      send_kw_instr(2, 0, route_id, {}, {{alpha_id, 1}, {alpha_id, 2}}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->header.class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);

  const sputnik::runtime::ExecutionResult exec =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(!exec.ok(), "duplicate keyword with bad value should fail");
  expect(exec.fault.has_value() && exec.fault->error_name == "NameError",
         "keyword values should be read before duplicate keyword detection");
}

void test_runtime_keyword_shape_cache_canonicalizes_keyword_order() {
  using namespace sputnik::bytecode;

  BcModule module;
  const std::uint32_t box_id = ensure_symbol_id(&module, "Box");
  const std::uint32_t route_id = ensure_symbol_id(&module, "route");
  const std::uint32_t alpha_id = ensure_symbol_id(&module, "α");
  const std::uint32_t beta_id = ensure_symbol_id(&module, "β");
  const std::uint32_t alpha_string_id = append_string(&module, "α");
  const std::uint32_t beta_string_id = append_string(&module, "β");
  append_path_const(&module, {});

  BcClass box;
  box.class_name_sym_id = box_id;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod route;
  route.selector_sym_id = route_id;
  route.owner_dispatch_ref = 0;
  route.entry_code_id = 2;
  route.flags = 1;
  route.params.push_back({alpha_id, alpha_string_id, kMethodParamFlagKeyword});
  route.params.push_back({beta_id, beta_string_id, kMethodParamFlagKeyword});
  module.methods.push_back(route);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 7;
  caller.instructions.push_back(
      send_kw_instr(5, 0, route_id, {}, {{alpha_id, 1}, {beta_id, 2}}, -1, 0));
  caller.instructions.push_back(
      send_kw_instr(6, 0, route_id, {}, {{beta_id, 4}, {alpha_id, 3}}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{6, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 2;
  body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->header.class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);

  const sputnik::runtime::ExecutionResult exec = world.execute(
      1,
      {sputnik::runtime::Value::instance(instance),
       sputnik::runtime::Value::integer(3), sputnik::runtime::Value::integer(4),
       sputnik::runtime::Value::integer(8), sputnik::runtime::Value::integer(9)});
  expect(exec.ok(), "keyword shape cache order probe failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 8,
         "reversed keyword order should still bind by name");
  const sputnik::runtime::RuntimeDispatchCacheStats stats =
      world.dispatch_cache_stats();
  expect(stats.call_cache_entries == 1, "keyword cache should keep one entry");
  expect(stats.call_cache_misses == 1 && stats.call_cache_updates == 1 &&
             stats.call_cache_hits == 1,
         "canonical keyword shape should hit for reversed keyword order");
}

void test_runtime_call_cache_distinguishes_block_presence() {
  using namespace sputnik::bytecode;

  BcModule module;
  const std::uint32_t box_id = ensure_symbol_id(&module, "Box");
  const std::uint32_t value_id = ensure_symbol_id(&module, "value");
  append_path_const(&module, {});
  const std::uint32_t one_id = append_integer_const(&module, 1);

  BcClass box;
  box.class_name_sym_id = box_id;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod value;
  value.selector_sym_id = value_id;
  value.owner_dispatch_ref = 0;
  value.entry_code_id = 2;
  value.flags = 1;
  module.methods.push_back(value);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 4;
  caller.instructions.push_back(send_instr(2, 0, value_id, {}, -1, 0));
  caller.instructions.push_back(send_instr(3, 0, value_id, {}, 1, 0));
  caller.instructions.push_back({Opcode::Return, {{3, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.instructions.push_back({Opcode::LoadK, {{0, false}, {one_id, false}}});
  body.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode block;
  block.code_id = 3;
  block.kind = CodeKind::Block;
  block.reg_count = 1;
  block.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body, block};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->header.class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);

  const sputnik::runtime::ExecutionResult exec = world.execute(
      1, {sputnik::runtime::Value::instance(instance), make_closure_value(3)});
  expect(exec.ok(), "block presence cache guard probe failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 1,
         "block-presence probe should return method value");
  const sputnik::runtime::RuntimeDispatchCacheStats stats =
      world.dispatch_cache_stats();
  expect(stats.call_cache_entries == 1, "block guard should reuse site entry");
  expect(stats.call_cache_hits == 0 && stats.call_cache_misses == 2 &&
             stats.call_cache_updates == 2,
         "block presence should force a call-cache miss for same site");
}

void test_runtime_keyword_call_cache_invalidates_on_world_epoch() {
  using namespace sputnik::bytecode;

  BcModule module;
  const std::uint32_t box_id = ensure_symbol_id(&module, "Box");
  const std::uint32_t route_id = ensure_symbol_id(&module, "route");
  const std::uint32_t alpha_id = ensure_symbol_id(&module, "α");
  const std::uint32_t alpha_string_id = append_string(&module, "α");
  append_path_const(&module, {});
  const std::uint32_t one_id = append_integer_const(&module, 1);
  const std::uint32_t two_id = append_integer_const(&module, 2);

  BcClass box;
  box.class_name_sym_id = box_id;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod original;
  original.selector_sym_id = route_id;
  original.owner_dispatch_ref = 0;
  original.entry_code_id = 2;
  original.flags = 1;
  original.params.push_back(
      {alpha_id, alpha_string_id, kMethodParamFlagKeyword});
  module.methods.push_back(original);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 3;
  caller.instructions.push_back(
      send_kw_instr(2, 0, route_id, {}, {{alpha_id, 1}}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode body_one;
  body_one.code_id = 2;
  body_one.kind = CodeKind::Method;
  body_one.reg_count = 1;
  body_one.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {one_id, false}}});
  body_one.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode body_two;
  body_two.code_id = 3;
  body_two.kind = CodeKind::Method;
  body_two.reg_count = 1;
  body_two.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {two_id, false}}});
  body_two.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body_one, body_two};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->header.class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);

  const sputnik::runtime::ExecutionResult before =
      world.execute(1, {sputnik::runtime::Value::instance(instance),
                        sputnik::runtime::Value::integer(9)});
  expect(before.ok(), "keyword cache preflight send failed");
  expect(before.value.is_integer() && before.value.as_integer() == 1,
         "initial keyword method should return original value");
  sputnik::runtime::RuntimeDispatchCacheStats stats =
      world.dispatch_cache_stats();
  expect(stats.call_cache_misses == 1 && stats.call_cache_updates == 1 &&
             stats.call_cache_hits == 0,
         "initial keyword call should populate cache after one miss");

  const std::uint64_t epoch_before = world.world_epoch();
  BcMethod replacement = original;
  replacement.entry_code_id = 3;
  const sputnik::runtime::ExecutionResult defined =
      world.define_instance_method(0, replacement);
  expect(defined.ok(), "keyword cache method replacement failed");
  expect(world.world_epoch() == epoch_before + 1,
         "keyword method replacement should bump world epoch");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance),
                        sputnik::runtime::Value::integer(9)});
  expect(after.ok(), "keyword cache post-mutation send failed");
  expect(after.value.is_integer() && after.value.as_integer() == 2,
         "keyword call cache should invalidate after world mutation");
  stats = world.dispatch_cache_stats();
  expect(stats.call_cache_misses == 2 && stats.call_cache_updates == 2 &&
             stats.call_cache_hits == 0,
         "stale keyword cache entry should miss and refresh after epoch bump");
}

void test_execute_emitted_class_method_send() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Particle:\n"
              "  class_method def find(id):\n"
              "    id\n"
              "\n"
              "def probe():\n"
              "  Particle.find(4)\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "probe method exists");
  sputnik::runtime::RuntimeWorld table_world(emit_result.module);
  expect(table_world.method_table_size(
             0, sputnik::runtime::MethodTableSide::Class) == 1,
         "class-side method table should include emitted class method");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "class-side send execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 4,
         "class-side send should return class method result");
}

void test_execute_emitted_constructor_call() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Particle:\n"
              "  def init(x):\n"
              "    @mass = x\n"
              "  def mass():\n"
              "    @mass\n"
              "\n"
              "def probe():\n"
              "  Particle(4).mass()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "constructor probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "constructor call execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 4,
         "constructor call should return initialized ivar");
}

void test_execute_emitted_constructor_auto_assign() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Particle:\n"
              "  def init(@масса)\n"
              "  def масса():\n"
              "    @масса\n"
              "\n"
              "def probe():\n"
              "  Particle(7).масса()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "auto-assign probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "constructor auto-assign execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 7,
         "constructor auto-assign should materialize ivar");
}

void test_after_init_and_instance_fields() {
  std::ifstream source_file("corpus/run/instance_fields_after_init/source.s");
  expect(source_file.good(), "object lifecycle corpus source exists");
  const std::string source((std::istreambuf_iterator<char>(source_file)),
                           std::istreambuf_iterator<char>());
  const auto emitted = emit_ok(source);
  const auto *probe = method_by_name(emitted.module, "probe");
  expect(probe != nullptr, "object lifecycle probe exists");
  const auto result = sputnik::runtime::execute_code(emitted.module,
                                                  probe->entry_code_id);
  expect(result.ok(), result.fault.has_value() ? result.fault->message
                                             : "object lifecycle execution");
  expect(result.value.is_bool() && result.value.as_bool(),
         "object lifecycle and field snapshots pass");

  const auto parked = emit_ok(
      "import task\n"
      "class Parked:\n"
      "  attr ready\n"
      "  def init():\n"
      "    @ready = 0\n"
      "    task.sleep(1)\n"
      "    @ready = 1\n"
      "  def after_init!():\n"
      "    task.sleep(1)\n"
      "    @ready += 1\n"
      "def probe():\n"
      "  worker = task.spawn: Parked().ready\n"
      "  worker.wait() == 2\n");
  const auto *parked_probe = method_by_name(parked.module, "probe");
  expect(parked_probe != nullptr, "suspending constructor probe exists");
  const auto parks_before =
      sputnik::runtime::runtime_cooperative_task_park_count();
  const auto parked_result = sputnik::runtime::execute_code(
      parked.module, parked_probe->entry_code_id);
  expect(parked_result.ok() && parked_result.value.is_bool() &&
             parked_result.value.as_bool(),
         "constructor waits for suspended init and after_init!");
  expect(sputnik::runtime::runtime_cooperative_task_park_count() - parks_before ==
             2U,
         "both init and after_init! park and resume cooperatively");
}

void test_execute_bodyless_class_and_null_equality() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class B\n"
              "first = B()\n"
              "second = B()\n"
              "[first == null, first != null, null == first, first == first, "
              "first == second]\n");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, emit_result.module.init.entry_code_id);
  expect(exec.ok(), "bodyless class and instance equality execution failed");
  expect(exec.value.is_list(), "equality probe returns a list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list =
      exec.value.as_list();
  expect(list != nullptr && list->items.size() == 5U,
         "equality probe list shape");
  expect(list->items[0].is_bool() && !list->items[0].as_bool(),
         "instance == null is false");
  expect(list->items[1].is_bool() && list->items[1].as_bool(),
         "instance != null is true");
  expect(list->items[2].is_bool() && !list->items[2].as_bool(),
         "null == instance is false");
  expect(list->items[3].is_bool() && list->items[3].as_bool(),
         "same instance equality falls back to identity");
  expect(list->items[4].is_bool() && !list->items[4].as_bool(),
         "different instances are not equal by default");
}

void test_execute_emitted_constructor_default() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Particle:\n"
              "  def init(x, y = x + 1):\n"
              "    @mass = y\n"
              "  def mass():\n"
              "    @mass\n"
              "\n"
              "def probe():\n"
              "  Particle(4).mass()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "constructor default probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "constructor default execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 5,
         "constructor default should materialize trailing default param");
}

void test_execute_emitted_cvar_store_and_load() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Settings:\n"
              "  class_method def set(x):\n"
              "    @@ρ = x\n"
              "  class_method def get():\n"
              "    @@ρ\n"
              "\n"
              "def probe():\n"
              "  Settings.set(13)\n"
              "  Settings.get()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "cvar probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "cvar store/load execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 13,
         "class variable should round-trip through emitted methods");
}

void test_execute_emitted_constructor_cvar_auto_assign() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Settings:\n"
              "  def init(@@ρ)\n"
              "  class_method def ρ():\n"
              "    @@ρ\n"
              "\n"
              "def probe():\n"
              "  Settings(17)\n"
              "  Settings.ρ()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "cvar auto-assign probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "cvar auto-assign execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 17,
         "constructor auto-assign should materialize class variable");
}

void test_execute_emitted_superclass_dispatch() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Base:\n"
              "  def mass():\n"
              "    11\n"
              "\n"
              "class Particle < Base:\n"
              "  def own():\n"
              "    0\n"
              "\n"
              "def probe():\n"
              "  Particle().mass()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "superclass probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "superclass dispatch execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 11,
         "instance SEND should fall through superclass chain");
}

void test_execute_emitted_include_linearization() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("mixin Older:\n"
              "  def value():\n"
              "    1\n"
              "\n"
              "mixin Newer:\n"
              "  def value():\n"
              "    2\n"
              "\n"
              "class Box:\n"
              "  include Older, Newer\n"
              "\n"
              "def probe():\n"
              "  Box().value()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "include probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "include dispatch execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "later include should win in instance-side lookup");
}

void test_execute_emitted_extend_linearization() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("mixin Tagged:\n"
                                                          "  def label():\n"
                                                          "    23\n"
                                                          "\n"
                                                          "class Box:\n"
                                                          "  extend Tagged\n"
                                                          "\n"
                                                          "def probe():\n"
                                                          "  Box.label()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "extend probe method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "extend dispatch execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 23,
         "class-side lookup should see extended mixin methods");
}

void test_execute_emitted_method_missing_instance() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Proxy:\n"
              "  def method_missing(name, α:):\n"
              "    α\n"
              "\n"
              "def probe():\n"
              "  Proxy().unknown(α: 5)\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "instance method_missing probe exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "instance method_missing execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 5,
         "method_missing should receive forwarded keyword arguments");
}

void test_execute_emitted_method_missing_class_side() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Proxy:\n"
              "  class_method def method_missing(name):\n"
              "    29\n"
              "\n"
              "def probe():\n"
              "  Proxy.unknown()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "class method_missing probe exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(exec.ok(), "class method_missing execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 29,
         "class-side miss should fall back to class method_missing");
}

void test_method_missing_does_not_recurse() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Proxy:\n"
              "  def own():\n"
              "    0\n"
              "\n"
              "def probe():\n"
              "  Proxy().method_missing()\n");
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(emit_result.module, "probe");
  expect(probe != nullptr, "non-recursive method_missing probe exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, probe->entry_code_id);
  expect(!exec.ok(), "missing method_missing should fail");
  expect(exec.fault.has_value() && exec.fault->error_name == "NoMethodError",
         "method_missing selector should not recurse into itself");
}

void test_execute_emitted_case_literal() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def classify(x):\n"
                                                          "  case x:\n"
                                                          "    when 1:\n"
                                                          "      11\n"
                                                          "    else:\n"
                                                          "      0\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "classify");
  expect(method != nullptr, "literal case method exists");

  const sputnik::runtime::ExecutionResult hit =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id,
                                   {sputnik::runtime::Value::integer(1)});
  expect(hit.ok(), "literal case hit failed");
  expect(hit.value.is_integer() && hit.value.as_integer() == 11,
         "literal case should take matching arm");

  const sputnik::runtime::ExecutionResult miss =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id,
                                   {sputnik::runtime::Value::integer(2)});
  expect(miss.ok(), "literal case miss failed");
  expect(miss.value.is_integer() && miss.value.as_integer() == 0,
         "literal case should take else arm");
}

void test_execute_emitted_case_pin() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def same(x, y):\n"
                                                          "  case y:\n"
                                                          "    when ^x:\n"
                                                          "      1\n"
                                                          "    else:\n"
                                                          "      0\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "same");
  expect(method != nullptr, "pin case method exists");

  const sputnik::runtime::ExecutionResult hit = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {sputnik::runtime::Value::integer(7), sputnik::runtime::Value::integer(7)});
  expect(hit.ok(), "pin case hit failed");
  expect(hit.value.is_integer() && hit.value.as_integer() == 1,
         "pin case should match equal value");

  const sputnik::runtime::ExecutionResult miss = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {sputnik::runtime::Value::integer(7), sputnik::runtime::Value::integer(8)});
  expect(miss.ok(), "pin case miss failed");
  expect(miss.value.is_integer() && miss.value.as_integer() == 0,
         "pin case should fall through to else");
}

void test_execute_emitted_case_bind() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def mirror(x):\n"
                                                          "  case x:\n"
                                                          "    when y:\n"
                                                          "      y\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "mirror");
  expect(method != nullptr, "bind case method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id,
                                   {sputnik::runtime::Value::integer(9)});
  expect(exec.ok(), "bind case execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 9,
         "bind case should materialize bound local");
}

void test_execute_emitted_case_bang_failure() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("def classify!(x):\n"
                                                          "  case! x:\n"
                                                          "    when 1:\n"
                                                          "      11\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "classify!");
  expect(method != nullptr, "case! method exists");

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id,
                                   {sputnik::runtime::Value::integer(2)});
  expect(!exec.ok(), "case! miss should fail");
  expect(exec.fault.has_value() && exec.fault->error_name == "MatchError",
         "case! miss should raise MatchError");
}

void test_execute_emitted_case_const_class() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("class Marker:\n"
                                                          "  def own():\n"
                                                          "    0\n"
                                                          "\n"
                                                          "def classify(x):\n"
                                                          "  case x:\n"
                                                          "    when Marker:\n"
                                                          "      1\n"
                                                          "    else:\n"
                                                          "      0\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "classify");
  expect(method != nullptr, "const class case method exists");
  expect(!emit_result.module.classes.empty(), "marker class emitted");

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult hit =
      sputnik::runtime::execute_code(emit_result.module, method->entry_code_id,
                                   {sputnik::runtime::Value::instance(instance)});
  expect(hit.ok(), "const class case hit failed");
  expect(hit.value.is_integer() && hit.value.as_integer() == 1,
         "const class pattern should match instance of class");
}

void test_execute_emitted_case_list_exact() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("def second(values):\n"
              "  case values:\n"
              "    when [1, x]:\n"
              "      x\n"
              "    else:\n"
              "      0\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "second");
  expect(method != nullptr, "list exact case method exists");

  const sputnik::runtime::ExecutionResult hit = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {sputnik::runtime::make_list_value({sputnik::runtime::Value::integer(1),
                                        sputnik::runtime::Value::integer(9)})});
  expect(hit.ok(), "list exact case hit failed");
  expect(hit.value.is_integer() && hit.value.as_integer() == 9,
         "list exact case should bind second element");

  const sputnik::runtime::ExecutionResult miss = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {sputnik::runtime::make_list_value({sputnik::runtime::Value::integer(1),
                                        sputnik::runtime::Value::integer(9),
                                        sputnik::runtime::Value::integer(10)})});
  expect(miss.ok(), "list exact case miss failed");
  expect(miss.value.is_integer() && miss.value.as_integer() == 0,
         "list exact case should reject extra elements");
}

void test_execute_emitted_pattern_assign_list_rest() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("def unpack(values):\n"
              "  [head, *tail] = values\n"
              "  tail\n");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "unpack");
  expect(method != nullptr, "pattern assignment method exists");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {sputnik::runtime::make_list_value({sputnik::runtime::Value::integer(3),
                                        sputnik::runtime::Value::integer(4),
                                        sputnik::runtime::Value::integer(5)})});
  expect(exec.ok(), "pattern assignment execution failed");
  expect(exec.value.is_list(), "pattern assignment tail should be a list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> tail =
      exec.value.as_list();
  expect(tail != nullptr && tail->items.size() == 2,
         "pattern assignment tail should have two items");
  expect(tail->items[0].is_integer() && tail->items[0].as_integer() == 4 &&
             tail->items[1].is_integer() && tail->items[1].as_integer() == 5,
         "pattern assignment tail should contain remaining elements");
}

void test_execute_emitted_case_map_rest() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def capture(payload):\n"
                                                    "  case payload:\n"
                                                    "    when {a:, **rest}:\n"
                                                    "      rest\n"
                                                    "    else:\n"
                                                    "      null\n");
  ensure_symbol_id(&emit_result.module, "b");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "capture");
  expect(method != nullptr, "map-rest case method exists");

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {make_symbol_map(emit_result.module,
                       {{"a", sputnik::runtime::Value::integer(1)},
                        {"b", sputnik::runtime::Value::integer(7)}})});
  expect(exec.ok(), "map-rest case execution failed");
  expect(exec.value.is_map(), "map-rest case should return rest map");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::MapValue> rest =
      exec.value.as_map();
  expect(rest != nullptr && rest->entries.size() == 1,
         "map-rest case should keep one extra key");
  expect(rest->entries[0].symbol_id ==
                 symbol_id_or_die(emit_result.module, "b") &&
             rest->entries[0].value.is_integer() &&
             rest->entries[0].value.as_integer() == 7,
         "map-rest case should capture remaining field");
}

void test_execute_scattered_pattern_assignment() {
  auto emitted = emit_ok("def hold(&block): &block\n"
                         "def unpack(a, untouched, b):\n"
                         "  getter = hold(): (a, b)\n"
                         "  (a, b) = (b, a)\n"
                         "  [a, untouched, b, getter()]\n"
                         "def failure(a, untouched, b):\n"
                         "  try:\n"
                         "    (a, 8, b) = (30, 9, 40)\n"
                         "  rescue MatchError:\n"
                         "    null\n"
                         "  [a, untouched, b]\n"
                         "def original_rhs(a, untouched, b):\n"
                         "  (a, b) = a\n"
                         "def list_rest(head, untouched, tail):\n"
                         "  [head, *tail] = [3, 4, 5]\n"
                         "  [head, untouched, tail]\n"
                         "def map_rest(a, untouched, rest):\n"
                         "  {a:, **rest} = {a: 3, b: 4}\n"
                         "  [a, untouched, rest]\n"
                         "def after_if(a, untouched, b):\n"
                         "  prepared = if a > 0:\n"
                         "    (b, a)\n"
                         "  else:\n"
                         "    (a, b)\n"
                         "  (a, b) = prepared\n"
                         "  [a, untouched, b]\n");
  const std::vector<sputnik::runtime::Value> args = {
      sputnik::runtime::Value::integer(1), sputnik::runtime::Value::integer(2),
      sputnik::runtime::Value::integer(3)};
  const auto *method = method_by_name(emitted.module, "unpack");
  const auto success = sputnik::runtime::execute_code(emitted.module, method->entry_code_id, args);
  expect(success.ok() && success.value.is_list(), "scattered swap executes");
  const auto result = success.value.as_list();
  expect(result->items[0].as_integer() == 3 && result->items[1].as_integer() == 2 &&
             result->items[2].as_integer() == 1, "scattered swap preserves unrelated parameter");
  expect(result->items[3].is_tuple() && result->items[3].as_tuple()->items[0].as_integer() == 3 &&
             result->items[3].as_tuple()->items[1].as_integer() == 1,
         "scattered assignment updates captured locals");
  method = method_by_name(emitted.module, "failure");
  const auto failure = sputnik::runtime::execute_code(emitted.module, method->entry_code_id, args);
  expect(failure.ok() && failure.value.is_list(),
         "failed scattered pattern is rescuable: " +
             (failure.fault ? failure.fault->error_name + ": " + failure.fault->message
                            : "unexpected return value"));
  const auto unchanged = failure.value.as_list();
  expect(unchanged->items[0].as_integer() == 1 && unchanged->items[1].as_integer() == 2 &&
             unchanged->items[2].as_integer() == 3, "failed pattern never partially commits destinations");
  method = method_by_name(emitted.module, "original_rhs");
  const auto rhs = sputnik::runtime::make_tuple_value({args[0], args[2]});
  const auto value = sputnik::runtime::execute_code(emitted.module, method->entry_code_id, {rhs, args[1], args[2]});
  expect(value.ok() && value.value.is_tuple() && value.value.as_tuple()->items[1].as_integer() == 3,
         "pattern assignment returns the original RHS even when assigning to its source local");
  method = method_by_name(emitted.module, "list_rest");
  const auto list = sputnik::runtime::execute_code(emitted.module, method->entry_code_id, args);
  expect(list.ok() && list.value.is_list(), "scattered list rest executes");
  const auto &list_values = list.value.as_list()->items;
  expect(list_values[0].as_integer() == 3 && list_values[1].as_integer() == 2 &&
             list_values[2].is_list() && list_values[2].as_list()->items.size() == 2 &&
             list_values[2].as_list()->items[0].as_integer() == 4 &&
             list_values[2].as_list()->items[1].as_integer() == 5,
         "scattered list rest materializes the committed tail");
  method = method_by_name(emitted.module, "map_rest");
  const auto map = sputnik::runtime::execute_code(emitted.module, method->entry_code_id, args);
  expect(map.ok() && map.value.is_list(), "scattered map rest executes");
  const auto &map_values = map.value.as_list()->items;
  expect(map_values[0].as_integer() == 3 && map_values[1].as_integer() == 2 &&
             map_values[2].is_map() && map_values[2].as_map()->entries.size() == 1 &&
             map_values[2].as_map()->entries[0].value.as_integer() == 4,
         "scattered map rest materializes only remaining keys");
  method = method_by_name(emitted.module, "after_if");
  const auto after_if = sputnik::runtime::execute_code(emitted.module, method->entry_code_id, args);
  expect(after_if.ok() && after_if.value.is_list() &&
             after_if.value.as_list()->items[0].as_integer() == 3 &&
             after_if.value.as_list()->items[2].as_integer() == 1,
         "tuple assignment after a multiline conditional starts a new statement");
}

void test_execute_emitted_case_map_strict_null() {
  sputnik::bytecode::EmitResult emit_result = emit_ok("def strict(payload):\n"
                                                    "  case payload:\n"
                                                    "    when {a:, **null}:\n"
                                                    "      1\n"
                                                    "    else:\n"
                                                    "      0\n");
  ensure_symbol_id(&emit_result.module, "b");
  const sputnik::bytecode::BcMethod *method =
      method_by_name(emit_result.module, "strict");
  expect(method != nullptr, "strict map case method exists");

  const sputnik::runtime::ExecutionResult exact = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {make_symbol_map(emit_result.module,
                       {{"a", sputnik::runtime::Value::integer(1)}})});
  expect(exact.ok(), "strict map exact execution failed");
  expect(exact.value.is_integer() && exact.value.as_integer() == 1,
         "strict map should accept exact key set");

  const sputnik::runtime::ExecutionResult extra = sputnik::runtime::execute_code(
      emit_result.module, method->entry_code_id,
      {make_symbol_map(emit_result.module,
                       {{"a", sputnik::runtime::Value::integer(1)},
                        {"b", sputnik::runtime::Value::integer(2)}})});
  expect(extra.ok(), "strict map extra-key execution failed");
  expect(extra.value.is_integer() && extra.value.as_integer() == 0,
         "strict map should reject extra keys");
}

void test_execute_emitted_clause_method_dispatch() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Particle:\n"
              "  def mass(0): 1\n"
              "  def mass(n) if n > 0: n\n"
              "\n"
              "def zero():\n"
              "  Particle().mass(0)\n"
              "\n"
              "def positive():\n"
              "  Particle().mass(4)\n"
              "\n"
              "def negative():\n"
              "  Particle().mass(2 - 3)\n");
  const sputnik::bytecode::BcMethod *zero =
      method_by_name(emit_result.module, "zero");
  const sputnik::bytecode::BcMethod *positive =
      method_by_name(emit_result.module, "positive");
  const sputnik::bytecode::BcMethod *negative =
      method_by_name(emit_result.module, "negative");
  expect(zero != nullptr && positive != nullptr && negative != nullptr,
         "clause dispatch probes exist");

  const sputnik::runtime::ExecutionResult zero_result =
      sputnik::runtime::execute_code(emit_result.module, zero->entry_code_id);
  expect(zero_result.ok(), "clause dispatch zero execution failed");
  expect(zero_result.value.is_integer() && zero_result.value.as_integer() == 1,
         "first clause should match zero");

  const sputnik::runtime::ExecutionResult positive_result =
      sputnik::runtime::execute_code(emit_result.module, positive->entry_code_id);
  expect(positive_result.ok(), "clause dispatch positive execution failed");
  expect(positive_result.value.is_integer() &&
             positive_result.value.as_integer() == 4,
         "guarded clause should match positive argument");

  const sputnik::runtime::ExecutionResult negative_result =
      sputnik::runtime::execute_code(emit_result.module, negative->entry_code_id);
  expect(!negative_result.ok(), "clause dispatch miss should fail");
  expect(negative_result.fault.has_value() &&
             negative_result.fault->error_name == "MatchError",
         "clause dispatch miss should raise MatchError");
}

void test_manual_make_map() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"α", "β"};

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  Constant two;
  two.kind = ConstantKind::Integer;
  two.int_value = 2;
  module.const_pool = {one, two};

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 4;
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  code.instructions.push_back({Opcode::LoadK, {{1, false}, {1, false}}});
  code.instructions.push_back({Opcode::MakeMap,
                               {{2, false},
                                {2, false},
                                {0, false},
                                {0, false},
                                {1, false},
                                {1, false}}});
  code.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects.push_back(code);

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1);
  expect(exec.ok(), "MAKE_MAP execution failed");
  expect(exec.value.is_map(), "MAKE_MAP should materialize map value");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::MapValue> map =
      exec.value.as_map();
  expect(map != nullptr && map->entries.size() == 2,
         "MAKE_MAP should preserve two entries");
  expect(map->entries[0].symbol_id == 0 && map->entries[0].value.is_integer() &&
             map->entries[0].value.as_integer() == 1,
         "MAKE_MAP should preserve first entry");
  expect(map->entries[1].symbol_id == 1 && map->entries[1].value.is_integer() &&
             map->entries[1].value.as_integer() == 2,
         "MAKE_MAP should preserve second entry");
}

void expect_integer_list(const sputnik::runtime::Value &value,
                         const std::vector<std::int64_t> &expected,
                         const std::string &message) {
  expect(value.is_list(), message + " should be a list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list =
      value.as_list();
  expect(list != nullptr && list->items.size() == expected.size(),
         message + " list size");
  for (std::size_t i = 0; i < expected.size(); ++i) {
    expect(list->items[i].is_integer() &&
               list->items[i].as_integer() == expected[i],
           message + " item " + std::to_string(i));
  }
}

void test_execute_emitted_control_condition_assignment() {
  const sputnik::runtime::ExecutionResult if_assign = execute_emitted_init(
      "def value():\n"
      "  4\n"
      "if x = value():\n"
      "  x + 1\n"
      "else:\n"
      "  0\n");
  expect(if_assign.ok(), "if assignment condition execution failed");
  expect(if_assign.value.is_integer() && if_assign.value.as_integer() == 5,
         "if assignment condition should return assigned value");

  const sputnik::runtime::ExecutionResult while_assign = execute_emitted_init(
      "class Accum:\n"
      "  def init(@values)\n"
      "  def pop():\n"
      "    @values.pop!()\n"
      "accum = Accum([0,1,2,3])\n"
      "seen = []\n"
      "while x = accum.pop:\n"
      "  seen.push!(x)\n"
      "seen\n");
  expect(while_assign.ok(), "while assignment condition execution failed");
  expect_integer_list(while_assign.value, {3, 2, 1, 0},
                      "while assignment condition");

  const sputnik::runtime::ExecutionResult while_assign_and =
      execute_emitted_init("class Accum:\n"
                           "  def init(@values)\n"
                           "  def pop():\n"
                           "    @values.pop!()\n"
                           "accum = Accum([0,1,2,3])\n"
                           "seen = []\n"
                           "while x = accum.pop and x > 1:\n"
                           "  seen.push!(x)\n"
                           "seen\n");
  expect(while_assign_and.ok(),
         "while assignment-and condition execution failed");
  expect_integer_list(while_assign_and.value, {3, 2},
                      "while assignment-and condition");
}

sputnik::runtime::ExecutionResult
execute_emitted_init(const std::string &source) {
  const sputnik::bytecode::EmitResult emit_result = emit_ok(source);
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id, "emitted module init exists");
  return sputnik::runtime::execute_code(decoded.module,
                                      decoded.module.init.entry_code_id);
}

sputnik::runtime::ExecutionResult execute_emitted_init_with_errors(
    const std::string &source,
    const sputnik::runtime::RuntimeErrorRegistry &errors) {
  const sputnik::bytecode::EmitResult emit_result = emit_ok(source);
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id, "emitted module init exists");
  sputnik::runtime::RuntimeVmExecutionContext context;
  context.error_registry = &errors;
  return sputnik::runtime::execute_runtime_vm(
      decoded.module, std::move(context), decoded.module.init.entry_code_id, {},
      sputnik::runtime::Value::null(), sputnik::runtime::Value::null());
}

void test_execute_emitted_v20_9_named_multiblock() {
  const sputnik::runtime::ExecutionResult multiblock = execute_emitted_init(
      "def request(value, &success:, &error: null):\n"
      "  success(value) + success(value)\n"
      "request(21) with:\n"
      "  success |response|:\n"
      "    response\n");
  expect(multiblock.ok(), "named multiblock execution failed");
  expect(multiblock.value.is_integer() &&
             multiblock.value.as_integer() == 42,
         "named multiblock closure can be invoked multiple times");

  const sputnik::runtime::ExecutionResult callable_values =
      execute_emitted_init(
          "def add_one(value): value + 1\n"
          "def invoke(value, &done:): done(value)\n"
          "callback = &add_one\n"
          "invoke(41, done: &callback)\n");
  expect(callable_values.ok() && callable_values.value.is_integer() &&
             callable_values.value.as_integer() == 42,
         "prebuilt callable values satisfy named callable parameters");

  const sputnik::runtime::ExecutionResult callable_object =
      execute_emitted_init(
          "class AddOne:\n"
          "  def call(value): value + 1\n"
          "def invoke(value, &done:): done(value)\n"
          "invoke(41, done: AddOne())\n");
  expect(callable_object.ok() && callable_object.value.is_integer() &&
             callable_object.value.as_integer() == 42,
         "objects implementing call satisfy named callable parameters");

  const sputnik::runtime::ExecutionResult reflective = execute_emitted_init(
      "class Client:\n"
      "  def request(value, &success:): success(value)\n"
      "client = Client()\n"
      "send(client, :request, 21) with:\n"
      "  success:\n"
      "    _1 * 2\n");
  expect(reflective.ok() && reflective.value.is_integer() &&
             reflective.value.as_integer() == 42,
         "reflective send forwards multiblock entries as keywords");

  const sputnik::runtime::ExecutionResult nullable = execute_emitted_init(
      "def skip(&done: null): 42\n"
      "skip(done: null)\n");
  expect(nullable.ok() && nullable.value.is_integer() &&
             nullable.value.as_integer() == 42,
         "exact null default permits omitted and explicit null callbacks");

  const sputnik::runtime::ExecutionResult missing = execute_emitted_init(
      "def invoke(&done:): null\n"
      "invoke()\n");
  expect(!missing.ok() && missing.fault.has_value() &&
             missing.fault->error_name == "KeywordArgumentError" &&
             missing.fault->message.find("missing named callable argument "
                                         "`done`") != std::string::npos,
         "missing required named callable reports its keyword name");

  const sputnik::runtime::ExecutionResult non_callable = execute_emitted_init(
      "def invoke(&done:): null\n"
      "invoke(done: 42)\n");
  expect(!non_callable.ok() && non_callable.fault.has_value() &&
             non_callable.fault->error_name == "TypeError" &&
             non_callable.fault->message.find(
                 "named callable argument `done` must be callable; got Int") !=
                 std::string::npos,
         "non-callable explicit value reports named callable TypeError");

  const sputnik::runtime::ExecutionResult bad_default = execute_emitted_init(
      "def invoke(&done: 42): null\n"
      "invoke()\n");
  expect(!bad_default.ok() && bad_default.fault.has_value() &&
             bad_default.fault->error_name == "TypeError" &&
             bad_default.fault->message.find("`done`") != std::string::npos,
         "non-callable default is checked before method body execution");

  const sputnik::runtime::ExecutionResult spread_duplicate =
      execute_emitted_init(
          "def keep(value): value\n"
          "def invoke(&done:): null\n"
          "options = {done: &keep}\n"
          "invoke(**options) with:\n"
          "  done:\n"
          "    _1\n");
  expect(!spread_duplicate.ok() && spread_duplicate.fault.has_value() &&
             spread_duplicate.fault->error_name == "KeywordArgumentError",
         "keyword spread collision with multiblock is rejected at runtime");
}

const sputnik::runtime::ExecutionLocal *
execution_local_by_name(const sputnik::runtime::ExecutionResult &result,
                        const std::string &name) {
  for (const sputnik::runtime::ExecutionLocal &local : result.locals) {
    if (local.name == name) {
      return &local;
    }
  }
  return nullptr;
}

const sputnik::runtime::RuntimeDependency *
dependency_by_kind(const sputnik::runtime::RuntimeDependencySet &set,
                   sputnik::runtime::RuntimeDependencyKind kind) {
  for (const sputnik::runtime::RuntimeDependency &dependency : set.dependencies) {
    if (dependency.kind == kind) {
      return &dependency;
    }
  }
  return nullptr;
}

void test_execute_emitted_block_map_suffixes() {
  const sputnik::runtime::ExecutionResult implicit =
      execute_emitted_init("[1,2].map: _1 * 2\n");
  expect(implicit.ok(), "implicit placeholder map block should execute");
  expect_integer_list(implicit.value, {2, 4}, "implicit placeholder map block");

  const sputnik::runtime::ExecutionResult it_alias =
      execute_emitted_init("[1,2].map: $it * 2\n");
  expect(it_alias.ok(), "$it placeholder map block should execute");
  expect_integer_list(it_alias.value, {2, 4}, "$it placeholder map block");

  const sputnik::runtime::ExecutionResult indexed_it_alias =
      execute_emitted_init("def invoke(&blk):\n"
                           "  blk(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)\n"
                           "invoke(): $it1 + $it2 + $it3 + $it4 + $it5 + "
                           "$it6 + $it7 + $it8 + $it9 + $it10 * 10\n");
  expect(indexed_it_alias.ok(), "$itN placeholder block should execute");
  expect(indexed_it_alias.value.is_integer() &&
             indexed_it_alias.value.as_integer() == 145,
         "$it1 through $it10 preserve numeric positional argument order");

  const sputnik::runtime::ExecutionResult explicit_param =
      execute_emitted_init("[1,2].map |x|: x * 2\n");
  expect(explicit_param.ok(), "explicit param map block should execute");
  expect_integer_list(explicit_param.value, {2, 4}, "explicit param map block");

  const sputnik::runtime::ExecutionResult implicit_indented =
      execute_emitted_init("[1,2].map:\n"
                           "  doubled = _1 * 2\n"
                           "  doubled + 1\n");
  expect(implicit_indented.ok(),
         "implicit placeholder indented map block should execute");
  expect_integer_list(implicit_indented.value, {3, 5},
                      "implicit placeholder indented map block");

  const sputnik::runtime::ExecutionResult explicit_indented =
      execute_emitted_init("[1,2].map |x|:\n"
                           "  doubled = x * 2\n"
                           "  doubled + 1\n");
  expect(explicit_indented.ok(),
         "explicit param indented map block should execute");
  expect_integer_list(explicit_indented.value, {3, 5},
                      "explicit param indented map block");
}

void test_quick_sequence_block_sends() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "values = [1, 2, 3]\n"
      "seen = []\n"
      "each_result = values.each |value|:\n"
      "  seen.push!(value)\n"
      "  if value == 1:\n"
      "    values.push!(4)\n"
      "mapped = values.map |value|: value * 2\n"
      "all_positive = values.all? |value|: value > 0\n"
      "any_large = values.any? |value|: value > 3\n"
      "none_negative = values.none? |value|: value < 0\n"
      "[seen.count, values.count, each_result.count, mapped[3], "
      "all_positive, any_large, none_negative, values.length, "
      "\"Жa\".size, \"sputnik\".contains?(\"ut\"), "
      "\"sputnik\" == \"sputnik\", Str === \"x\", Int === 1, "
      "Array === values, Str === 1]\n");
  expect(exec.ok(), "quick sequence block sends should execute");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> parts =
      exec.value.is_list() ? exec.value.as_list() : nullptr;
  expect(parts != nullptr && parts->items.size() == 15,
         "quick sequence block sends result shape");
  expect(parts != nullptr && parts->items[0].is_integer() &&
             parts->items[0].as_integer() == 3 &&
             parts->items[1].is_integer() &&
             parts->items[1].as_integer() == 4 &&
             parts->items[2].is_integer() &&
             parts->items[2].as_integer() == 4 &&
             parts->items[3].is_integer() &&
             parts->items[3].as_integer() == 8,
         "quick each/map preserve snapshot and return semantics");
  expect(parts != nullptr && parts->items[4].is_bool() &&
             parts->items[4].as_bool() && parts->items[5].is_bool() &&
             parts->items[5].as_bool() && parts->items[6].is_bool() &&
             parts->items[6].as_bool(),
         "quick all?/any?/none? preserve predicate semantics");
  expect(parts != nullptr && parts->items[7].is_integer() &&
             parts->items[7].as_integer() == 4 &&
             parts->items[8].is_integer() &&
             parts->items[8].as_integer() == 2,
         "quick length/size preserve collection and UTF-8 semantics");
  expect(parts != nullptr && parts->items[9].is_bool() &&
             parts->items[9].as_bool(),
         "quick string contains? preserves byte substring semantics");
  expect(parts != nullptr && parts->items[10].is_bool() &&
             parts->items[10].as_bool() && parts->items[11].is_bool() &&
             parts->items[11].as_bool() && parts->items[12].is_bool() &&
             parts->items[12].as_bool() && parts->items[13].is_bool() &&
             parts->items[13].as_bool() && parts->items[14].is_bool() &&
             !parts->items[14].as_bool(),
         "quick primitive equality and native type matching preserve semantics");
}

void test_quick_constant_string_contains_predicate() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "sku = \"SPUTNIK-42\"\n"
      "valid_sku = sku.chars.all? |char|: \"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_\".contains?(char)\n"
      "invalid_sku = \"SPUTNIK!\".chars.all? |char|: \"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_\".contains?(char)\n"
      "digit_only = \"2048\".chars.none? |char|: \"ABC\".contains?(char)\n"
      "[valid_sku, invalid_sku, digit_only]\n");
  expect(exec.ok(), "constant string contains? predicate should execute");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.is_list() ? exec.value.as_list() : nullptr;
  expect(values != nullptr && values->items.size() == 3,
         "constant string contains? predicate result shape");
  expect(values != nullptr && values->items[0].is_bool() &&
             values->items[0].as_bool() && values->items[1].is_bool() &&
             !values->items[1].as_bool() && values->items[2].is_bool() &&
             values->items[2].as_bool(),
         "constant string contains? predicate preserves all?/none? semantics");
}

void test_string_contains_only() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "[\"header-name\".contains_only?(\"abcdefghijklmnopqrstuvwxyz-\"), "
      "\"bad name\".contains_only?(\"abcdefghijklmnopqrstuvwxyz-\"), "
      "\"hé!\".contains_only?(\"!éh\"), "
      "\"\".contains_only?(\"\"), \"x\".contains_only?(\"\")]\n");
  expect(exec.ok(), "String#contains_only? should execute");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> parts =
      exec.value.is_list() ? exec.value.as_list() : nullptr;
  expect(parts != nullptr && parts->items.size() == 5,
         "String#contains_only? result shape");
  expect(parts != nullptr && parts->items[0].is_bool() &&
             parts->items[0].as_bool() && parts->items[1].is_bool() &&
             !parts->items[1].as_bool() && parts->items[2].is_bool() &&
             parts->items[2].as_bool() && parts->items[3].is_bool() &&
             parts->items[3].as_bool() && parts->items[4].is_bool() &&
             !parts->items[4].as_bool(),
         "String#contains_only? preserves ASCII, UTF-8, and empty semantics");
}

void test_synchronous_collection_block_control_flow() {
  const sputnik::runtime::ExecutionResult nonlocal_return =
      execute_emitted_init(
          "def first_even(values):\n"
          "  values.each |value|:\n"
          "    if value == 4:\n"
          "      return value\n"
          "  0\n"
          "\n"
          "first_even([1, 4, 6])\n");
  expect(nonlocal_return.ok() && nonlocal_return.value.is_integer() &&
             nonlocal_return.value.as_integer() == 4,
         "return inside quick each exits the enclosing function");

  const sputnik::runtime::ExecutionResult return_through_ensure =
      execute_emitted_init(
          "log = []\n"
          "\n"
          "def guarded_each():\n"
          "  try:\n"
          "    [1].each |value|:\n"
          "      return value * 40\n"
          "    -1\n"
          "  ensure:\n"
          "    log.push!(\"ensure\")\n"
          "\n"
          "value = guarded_each()\n"
          "value == 40 and log[0] == \"ensure\"\n");
  expect(return_through_ensure.ok() &&
             return_through_ensure.value.is_bool() &&
             return_through_ensure.value.as_bool(),
         "non-local return through ensure preserves its dynamic target");

  const sputnik::runtime::ExecutionResult rescued =
      execute_emitted_init(
          "try:\n"
          "  [1].map |value|:\n"
          "    raise \"block failure\"\n"
          "rescue |error|:\n"
          "  7\n");
  expect(rescued.ok() && rescued.value.is_integer() &&
             rescued.value.as_integer() == 7,
         "raise inside quick map reaches the enclosing rescue");

  const sputnik::runtime::ExecutionResult caught =
      execute_emitted_init(
          "catch :done:\n"
          "  [1].all? |value|:\n"
          "    throw :done, 9\n");
  expect(caught.ok() && caught.value.is_integer() &&
             caught.value.as_integer() == 9,
         "throw inside quick all? reaches the enclosing catch");

  const sputnik::runtime::ExecutionResult map_nonlocal_return =
      execute_emitted_init(
          "def find_map_value(values):\n"
          "  values.each |key, value|:\n"
          "    return value if key == :second\n"
          "  0\n"
          "\n"
          "find_map_value({first: 3, second: 8})\n");
  expect(map_nonlocal_return.ok() &&
             map_nonlocal_return.value.is_integer() &&
             map_nonlocal_return.value.as_integer() == 8,
         "return inside quick Map#each exits the enclosing function");

  const sputnik::runtime::ExecutionResult rescued_map =
      execute_emitted_init(
          "try:\n"
          "  {first: 1, second: 2}.map |key, value|:\n"
          "    raise key.to_str if value == 2\n"
          "    value\n"
          "rescue |error|:\n"
          "  11\n");
  expect(rescued_map.ok() && rescued_map.value.is_integer() &&
             rescued_map.value.as_integer() == 11,
         "raise inside quick Map#map reaches the enclosing rescue");
}

void test_pooled_block_vm_refreshes_equal_sized_runtime_string_tables() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "class Box:\n"
      "  attr value\n"
      "  def init(@value)\n"
      "\n"
      "def decode_all(values):\n"
      "  boxes = []\n"
      "  values.each |value|:\n"
      "    [value].each |piece|:\n"
      "      boxes.push!(Box(Url.percent_decode(piece)))\n"
      "  boxes\n"
      "\n"
      "first = decode_all([\"people\", \"posts\"])\n"
      "second = [\"posts\", \"sputnik\"].map |value|:\n"
      "  Url.percent_decode(value)\n"
      "first_people = first[0].value\n"
      "first_posts = first[1].value\n"
      "[first_people, first_posts, second[0], second[1]].join(\"|\")\n");
  expect(exec.ok(),
         "pooled block VM runtime string synchronization should execute");
  const std::string text = string_value_text_or_die(
      exec.value, sputnik::bytecode::BcModule{}, exec);
  expect(text == "people|posts|posts|sputnik",
         "pooled block VM keeps runtime string ids content-stable");
}

void test_pooled_block_vm_refreshes_runtime_symbols() {
  const auto exec = execute_emitted_init(R"s(
def discard(value = "child-only".symbol): 0
def inspect(value, text = value.str): text

# Unused default results may still intern names. Parent interning and later
# default calls must preserve both tables across repeated child leases.
discard()
parent = "parent-only".symbol
observed = inspect(parent)
raise ValueError("stale child table") unless observed == "parent-only"
40.times |i|:
  expected = "dynamic-#{i}"
  parent = expected.symbol
  raise ValueError("stale parent symbol") unless inspect(parent) == expected
  stable = inspect(parent)
  raise ValueError("stale reused callback") unless stable == expected
true
)s");
  expect(exec.ok() && exec.value.is_bool() && exec.value.as_bool(),
         "pooled default names survive parent interning and reuse");
  expect(std::find(exec.runtime_symbols.begin(), exec.runtime_symbols.end(),
                   "child-only") != exec.runtime_symbols.end(),
         "unused default results still export their interned names");
}

void test_default_thunks_export_runtime_names() {
  std::ifstream source_file("corpus/run/default_runtime_names/source.s");
  expect(source_file.good(), "default runtime names corpus source exists");
  const std::string source((std::istreambuf_iterator<char>(source_file)),
                           std::istreambuf_iterator<char>());
  const auto emitted = emit_ok(source);
  const auto *probe = method_by_name(emitted.module, "probe");
  expect(probe != nullptr, "default runtime names probe exists");
  const auto result = sputnik::runtime::execute_code(emitted.module,
                                                   probe->entry_code_id);
  expect(result.ok(), result.fault.has_value() ? result.fault->message
                                             : "default runtime names execution");
  expect(result.value.is_bool() && result.value.as_bool(),
         "default names survive returns, dependencies and nesting");

  sputnik::runtime::RuntimeWorld world(emitted.module);
  const auto initialized = world.execute(emitted.module.init.entry_code_id);
  expect(initialized.ok(), "default runtime names world initializes");
  for (int repeat = 0; repeat < 2; ++repeat) {
    const auto executed = world.execute(probe->entry_code_id);
    expect(executed.ok() && executed.value.is_bool() && executed.value.as_bool(),
           "default runtime names survive persistent world execution");
  }
}

void test_faulting_default_exports_runtime_names() {
  const auto emitted = emit_ok(R"s(
def publish_then_fail(out):
  out.push!("fault-default-#{out.count}".symbol)
  raise ValueError("default failed")
def failing(out, value = publish_then_fail(out)): value
def read(out): out.last.str
)s");
  const auto *failing = method_by_name(emitted.module, "failing");
  const auto *read = method_by_name(emitted.module, "read");
  expect(failing != nullptr && read != nullptr, "faulting default methods exist");
  sputnik::runtime::RuntimeWorld world(emitted.module);
  expect(world.execute(emitted.module.init.entry_code_id).ok(),
         "faulting default world initializes");
  const auto published = sputnik::runtime::make_list_value({});
  for (std::size_t repeat = 0; repeat < 2; ++repeat) {
    const auto failed = world.execute(failing->entry_code_id, {published});
    expect(!failed.ok() && failed.fault.has_value() &&
               failed.fault->error_name == "ValueError" &&
               failed.fault->message == "default failed",
           "default keeps its original fault");
    expect(published.as_list()->items.size() == repeat + 1U &&
               published.as_list()->items.back().is_symbol(),
           "faulting default retains the published symbol");
    const auto observed = world.execute(read->entry_code_id, {published});
    expect(observed.ok(), "published default names survive failed execution");
    expect(string_value_text_or_die(observed.value, emitted.module, observed) ==
               "fault-default-" + std::to_string(repeat),
           "published symbol keeps its name after a default fault");
  }
}

void test_direct_entry_initialization_exports_default_names() {
  const auto emitted = emit_ok(R"s(
def intern(text, symbol = text.symbol): symbol
saved = intern("initialized-default")
def probe(): saved.str
)s");
  const auto *probe = method_by_name(emitted.module, "probe");
  expect(probe != nullptr, "initialized default probe exists");
  const auto result = sputnik::runtime::execute_code(emitted.module,
                                                   probe->entry_code_id);
  expect(result.ok(), "direct entry imports names interned in initialization");
  expect(string_value_text_or_die(result.value, emitted.module, result) ==
             "initialized-default",
         "default symbol captured during initialization remains readable");
}

void test_runtime_world_persists_runtime_strings_between_execute_calls() {
  const sputnik::bytecode::EmitResult emitted = emit_ok(
      "stored = []\n"
      "[\"people\", \"posts\"].each |value|:\n"
      "  stored.push!(Url.percent_decode(value))\n"
      "\n"
      "def main():\n"
      "  current = [\"posts\", \"sputnik\"].map |value|:\n"
      "    Url.percent_decode(value)\n"
      "  stored_people = stored[0]\n"
      "  stored_posts = stored[1]\n"
      "  current_posts = current[0]\n"
      "  current_sputnik = current[1]\n"
      "  [stored_people, stored_posts, current_posts, current_sputnik].join(\"|\")\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emitted.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id,
         "runtime world string persistence init exists");
  const sputnik::bytecode::BcMethod *main_method =
      method_by_name(decoded.module, "main");
  expect(main_method != nullptr, "runtime world string persistence main exists");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  const sputnik::runtime::ExecutionResult initialized =
      world.execute(decoded.module.init.entry_code_id);
  expect(initialized.ok(), "runtime world string persistence init executes");
  const sputnik::runtime::ExecutionResult executed =
      world.execute(main_method->entry_code_id);
  expect(executed.ok(), "runtime world string persistence main executes");
  expect(string_value_text_or_die(executed.value, decoded.module, executed) ==
             "people|posts|posts|sputnik",
         "runtime world keeps dynamic string ids stable across execute calls");
}

void test_runtime_world_shared_module_keeps_runtime_names_private() {
  sputnik::bytecode::BcModule source;
  source.strings.push_back("compiled");
  source.symbols.push_back("compiled_symbol");
  const auto module =
      std::make_shared<const sputnik::bytecode::BcModule>(std::move(source));
  sputnik::runtime::RuntimeWorld world(
      module, sputnik::runtime::RuntimeWorldOptions{});

  const sputnik::runtime::Value text = world.string_value("runtime");
  const sputnik::runtime::Value symbol = world.symbol_value("runtime_symbol");
  expect(text.is_string() && text.as_string().string_id == 1,
         "shared RuntimeWorld should append to its private string overlay");
  expect(symbol.is_symbol() && symbol.as_symbol().symbol_id == 1,
         "shared RuntimeWorld should append to its private symbol overlay");
  expect(module->strings.size() == 1 && module->strings[0] == "compiled",
         "shared RuntimeWorld must not mutate compiled strings");
  expect(module->symbols.size() == 1 &&
             module->symbols[0] == "compiled_symbol",
         "shared RuntimeWorld must not mutate compiled symbols");

  const sputnik::runtime::ExecutionResult size =
      world.invoke_native_stdlib_send(text, "size", {}, {},
                                      sputnik::runtime::Value::null(), false);
  expect(size.ok() && size.value.is_integer() &&
             size.value.as_integer() == 7,
         "shared RuntimeWorld should synchronize private names to its VM");
  expect(size.runtime_string_offset == 1 &&
             size.runtime_strings == std::vector<std::string>{"runtime"} &&
             size.runtime_symbol_offset == 1 &&
             size.runtime_symbols ==
                 std::vector<std::string>{"runtime_symbol"},
         "incremental native bridge calls should publish appended names");

  const sputnik::runtime::ExecutionResult unchanged =
      world.invoke_native_stdlib_send(text, "size", {}, {},
                                      sputnik::runtime::Value::null(), false);
  expect(unchanged.ok() && unchanged.runtime_strings.empty() &&
             unchanged.runtime_symbols.empty(),
         "incremental native bridge calls should omit unchanged name tables");

  const sputnik::runtime::ExecutionResult compatible =
      world.invoke_native_stdlib_send(text, "size");
  expect(compatible.ok() && compatible.runtime_strings.size() == 2 &&
             compatible.runtime_symbols.size() == 2,
         "default native bridge calls should keep full-table compatibility");
}

void test_runtime_world_reuses_native_bridge_session_after_stdlib_fault() {
  sputnik::bytecode::BcModule module;
  sputnik::runtime::RuntimeWorld world(module);

  const sputnik::runtime::Value first = world.string_value("sputnik");
  const sputnik::runtime::ExecutionResult first_size =
      world.invoke_native_stdlib_send(first, "size", {}, {},
                                      sputnik::runtime::Value::null());
  expect(first_size.ok() && first_size.value.is_integer() &&
             first_size.value.as_integer() == 7,
         "native stdlib session should execute its first send");

  const sputnik::runtime::ExecutionResult missing =
      world.invoke_native_stdlib_send(first, "missing_selector", {}, {},
                                      sputnik::runtime::Value::null());
  expect(!missing.ok() && missing.fault.has_value() &&
             missing.fault->error_name == "NoMethodError",
         "native stdlib session should report a missing selector");

  const sputnik::runtime::Value second = world.string_value("persistent");
  const sputnik::runtime::ExecutionResult second_size =
      world.invoke_native_stdlib_send(second, "size", {}, {},
                                      sputnik::runtime::Value::null());
  expect(second_size.ok() && second_size.value.is_integer() &&
             second_size.value.as_integer() == 10,
         "native stdlib session should clear fault state and synchronize "
         "new runtime strings");
  expect(world.string_value("persistent").as_string().string_id ==
             second.as_string().string_id,
         "RuntimeWorld string index should preserve the first interned id");
}

void test_execute_emitted_copy_graphs() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "class Box:\n"
      "  attr value\n"
      "  attr copied_from\n"
      "  def init(@value):\n"
      "    @copied_from = null\n"
      "  def init_copy(source):\n"
      "    @copied_from = source\n"
      "\n"
      "inner = [1]\n"
      "source = {items: inner}\n"
      "shallow = source.copy\n"
      "shallow[:extra] = 2\n"
      "shallow[:items].push!(3)\n"
      "deep = source.deep_copy\n"
      "deep[:items].push!(4)\n"
      "shared = []\n"
      "graph = [shared, shared]\n"
      "graph_copy = graph.deep_copy\n"
      "graph_copy[0].push!(5)\n"
      "cycle = []\n"
      "cycle.push!(cycle)\n"
      "cycle_copy = cycle.deep_copy\n"
      "cycle_copy[0].push!(6)\n"
      "set_source = Set{1, 2}\n"
      "set_copy = set_source.copy\n"
      "set_copy.add!(3)\n"
      "tuple_inner = []\n"
      "tuple_copy = (tuple_inner, 1).deep_copy\n"
      "tuple_copy[0].push!(10)\n"
      "strict_source = StrictMap{name: 1, \"name\": 2}\n"
      "strict_copy = strict_source.copy\n"
      "box = Box([7])\n"
      "box_copy = box.copy\n"
      "box_copy.value.push!(8)\n"
      "box_deep = box.deep_copy\n"
      "box_deep.value.push!(9)\n"
      "if source[?:extra].absent? and inner.count == 2 and "
      "deep[:items].count == 3 and graph_copy[1].count == 1 and "
      "shared.empty? and cycle.count == 1 and cycle_copy.count == 2 and "
      "set_source.count == 2 and set_copy.count == 3 and "
      "tuple_inner.empty? and tuple_copy[0].count == 1 and "
      "strict_copy.count == 2 and strict_copy[:name] == 1 and "
      "strict_copy[\"name\"] == 2 and "
      "box.value.count == 2 and box_deep.value.count == 3 and "
      "box_copy.copied_from == box and box_deep.copied_from == box:\n"
      "  42\n"
      "else:\n"
      "  0\n");
  expect(exec.ok(), "copy/deep_copy graph probe should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "copy contracts preserve shallow aliases and deep graph topology");
}

void test_execute_emitted_user_index_methods() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "class Bag:\n"
      "  def init():\n"
      "    @values = {}\n"
      "  def [](key):\n"
      "    @values[?key]\n"
      "  def []=(key, value):\n"
      "    @values[key] = value\n"
      "\n"
      "bag = Bag()\n"
      "bag[:answer] = 42\n"
      "bag[:answer]\n");
  expect(exec.ok(), "user-defined index methods should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "user-defined index setter/getter");
}

void test_execute_emitted_v20_5_array_generation_and_optional_access() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "generated = Array.of(4) |i|:\n"
      "  i + 1\n"
      "implicit = Array.of(3):\n"
      "  _1 * 2\n"
      "built = Array.build(3) |i|:\n"
      "  i + 10\n"
      "filled = Array.filled(4, false)\n"
      "numbers = [10, 20, 30]\n"
      "m = {a: 1, b: null}\n"
      "[generated[0], generated[3], implicit[2], built[1], filled[0], "
      "numbers[?0], numbers[?2], numbers[?3], numbers[?-1], "
      "numbers.has_index?(2), numbers.has_index?(3), m[?:a], m[?:b], "
      "m[?:c], m.contains?(:b), m.contains?(:c)]\n");
  expect(exec.ok(), "v20.5 array/optional access probe should execute");
  expect(exec.value.is_list(), "v20.5 probe should return list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.as_list();
  expect(values != nullptr && values->items.size() == 16,
         "v20.5 probe result shape");
  const std::vector<std::int64_t> int_indices = {0, 1, 2, 3, 5, 6, 8, 11};
  const std::vector<std::int64_t> int_values = {1, 4, 4, 11, 10, 30, 30, 1};
  for (std::size_t i = 0; i < int_indices.size(); ++i) {
    const std::size_t index = static_cast<std::size_t>(int_indices[i]);
    expect(values->items[index].is_integer() &&
               values->items[index].as_integer() == int_values[i],
           "v20.5 integer result " + std::to_string(index));
  }
  expect(values->items[4].is_bool() && !values->items[4].as_bool(),
         "Array.filled repeats false value");
  expect(values->items[7].is_null(), "array optional out of bounds is null");
  expect(values->items[9].is_bool() && values->items[9].as_bool(),
         "Array#has_index? present");
  expect(values->items[10].is_bool() && !values->items[10].as_bool(),
         "Array#has_index? absent");
  expect(values->items[12].is_null(), "map optional stored null is null");
  expect(values->items[13].is_null(), "map optional missing key is null");
  expect(values->items[14].is_bool() && values->items[14].as_bool(),
         "Map#contains? sees stored null key");
  expect(values->items[15].is_bool() && !values->items[15].as_bool(),
         "Map#contains? rejects missing key");

  const sputnik::runtime::ExecutionResult fresh =
      execute_emitted_init("Array.of(2):\n"
                           "  []\n");
  expect(fresh.ok() && fresh.value.is_list(),
         "Array.of should create nested arrays");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> fresh_items =
      fresh.value.as_list();
  expect(fresh_items != nullptr && fresh_items->items.size() == 2 &&
             fresh_items->items[0].is_list() &&
             fresh_items->items[1].is_list() &&
             fresh_items->items[0].as_list() != fresh_items->items[1].as_list(),
         "Array.of evaluates block once per slot");

  const sputnik::runtime::ExecutionResult shared =
      execute_emitted_init("Array.filled(2, [])\n");
  expect(shared.ok() && shared.value.is_list(),
         "Array.filled should create outer array");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> shared_items =
      shared.value.as_list();
  expect(shared_items != nullptr && shared_items->items.size() == 2 &&
             shared_items->items[0].is_list() &&
             shared_items->items[1].is_list() &&
             shared_items->items[0].as_list() ==
                 shared_items->items[1].as_list(),
         "Array.filled repeats the same value reference");

  const sputnik::runtime::ExecutionResult missing_block =
      execute_emitted_init("Array.of(1)\n");
  expect(!missing_block.ok() && missing_block.fault.has_value() &&
             missing_block.fault->error_name == "ArgumentError",
         "Array.of without block reports ArgumentError");

  const sputnik::runtime::ExecutionResult negative =
      execute_emitted_init("Array.filled(-1, 0)\n");
  expect(!negative.ok() && negative.fault.has_value() &&
             negative.fault->error_name == "ArgumentError",
         "Array.filled negative length reports ArgumentError");

  const sputnik::runtime::ExecutionResult non_int =
      execute_emitted_init("Array.filled(\"2\", 0)\n");
  expect(!non_int.ok() && non_int.fault.has_value() &&
             non_int.fault->error_name == "TypeError",
         "Array.filled non-Int length reports TypeError");
}

void expect_conditional_checks(const std::string &source) {
  const auto exec = execute_emitted_init(source);
  if (!exec.ok() && exec.fault.has_value()) {
    std::cerr << exec.fault->error_name << ": " << exec.fault->message << "\n";
  }
  expect(exec.ok() && exec.value.is_list(), "conditional assignment executes");
  const auto values = exec.value.as_list();
  for (std::size_t i = 0; i < values->items.size(); ++i) {
    expect(values->items[i].is_bool() && values->items[i].as_bool(),
           "conditional assignment check " + std::to_string(i));
  }
}

void test_runtime_conditional_assignment() {
  expect_conditional_checks(
      "calls = 0\n"
      "def fallback():\n"
      "  calls += 1\n"
      "  42\n"
      "a = null\n"
      "b = false\n"
      "c = false\n"
      "r1 = (a?=fallback())\n"
      "r2 = (b ?= fallback())\n"
      "r3 = (c or=fallback())\n"
      "r4 = (a or= fallback())\n"
      "z = 0\n"
      "s = \"\"\n"
      "xs = []\n"
      "m = {}\n"
      "z or= fallback()\n"
      "s ?= fallback()\n"
      "xs or= fallback()\n"
      "m ?= fallback()\n"
      "p = null\n"
      "q = null\n"
      "p ?= q or= 7\n"
      "def captured():\n"
      "  b ?= 9\n"
      "  b or= 10\n"
      "captured()\n"
      "[r1 == 42, r2 == false, r3 == 42, r4 == 42, calls == 2, "
      "z == 0, s == \"\", xs == [], m == {}, p == 7, q == 7, b == 10]\n");
  expect_conditional_checks(
      "m = {nil: null, flag: false, zero: 0}\n"
      "r1 = (m[:missing] ?= 1)\n"
      "r2 = (m[:nil] ?= 2)\n"
      "r3 = (m[:flag] ?= 3)\n"
      "r4 = (m[\"flag\"] or= 4)\n"
      "m[:zero] or= 99\n"
      "m[:other] or= 5\n"
      "strict = StrictMap{name: null}\n"
      "strict[\"name\"] ?= 6\n"
      "strict[:name] ?= 7\n"
      "xs = [null, false, 0]\n"
      "r5 = (xs[0] ?= 8)\n"
      "r6 = (xs[1] ?= 9)\n"
      "r7 = (xs[-2] or= 10)\n"
      "xs[-1] or= 11\n"
      "[r1 == 1, r2 == 2, r3 == false, r4 == 4, m[:zero] == 0, "
      "m[:other] == 5, strict[\"name\"] == 6, strict[:name] == 7, "
      "strict.count == 2, r5 == 8, r6 == false, r7 == 10, "
      "xs == [8, 10, 0]]\n");
}

void test_runtime_conditional_assignment_targets() {
  expect_conditional_checks(
      "events = []\n"
      "xs = [null]\n"
      "def target():\n"
      "  events.push!(:receiver)\n"
      "  xs\n"
      "def index():\n"
      "  events.push!(:index)\n"
      "  0\n"
      "def value():\n"
      "  events.push!(:rhs)\n"
      "  12\n"
      "target()[index()] ?= value()\n"
      "target()[index()] or= value()\n"
      "class Box:\n"
      "  def init():\n"
      "    @value = null\n"
      "    @gets = 0\n"
      "    @sets = 0\n"
      "  attr gets\n"
      "  attr sets\n"
      "  prop value:\n"
      "    get:\n"
      "      @gets += 1\n"
      "      @value\n"
      "    set(v):\n"
      "      @sets += 1\n"
      "      @value = v\n"
      "      999\n"
      "  def defaults():\n"
      "    @value ?= false\n"
      "    @value or= 13\n"
      "box = Box()\n"
      "r1 = (box.value ?= false)\n"
      "r2 = (box.value ?= 99)\n"
      "r3 = (box.value or= 14)\n"
      "r4 = (box.value or= 99)\n"
      "box2 = Box()\n"
      "r5 = box2.defaults()\n"
      "class Bag:\n"
      "  def init(): @values = {}\n"
      "  def []?(key): @values[?key]\n"
      "  def []=(key, v):\n"
      "    @values[key] = v\n"
      "    999\n"
      "bag = Bag()\n"
      "r6 = (bag[:key] ?= 15)\n"
      "r7 = (bag[:key] or= 99)\n"
      "[xs[0] == 12, events == [:receiver, :index, :rhs, :receiver, :index], "
      "r1 == false, r2 == false, r3 == 14, r4 == 14, "
      "box.gets == 4, box.sets == 2, r5 == 13, r6 == 15, r7 == 15]\n");
  expect_conditional_checks("a = null\n"
                            "7\n"
                            "a ?= $_\n"
                            "r = $_\n"
                            "m = {flag: false, yes: 1}\n"
                            "m.freeze()\n"
                            "r1 = (m[:flag] ?= 9)\n"
                            "r2 = (m[:yes] or= 9)\n"
                            "[a == 7, r == 7, r1 == false, r2 == 1]\n");
  for (const std::string &op : {std::string("?="), std::string("or=")}) {
    for (const auto &probe : std::vector<std::pair<std::string, std::string>>{
             {"xs = [null]\nxs[1] " + op + " 1\n", "IndexError"},
             {"xs = [null]\nxs[\"bad\"] " + op + " 1\n", "TypeError"},
             {"m = {}\nm.freeze()\nm[:key] " + op + " 1\n", "FrozenError"},
             {"xs = [null]\nxs.freeze()\nxs[0] " + op + " 1\n", "FrozenError"},
             {"a = null\na " + op + " raise ValueError(\"failure\")\n",
              "ValueError"}}) {
      const auto exec = execute_emitted_init(probe.first);
      expect(!exec.ok() && exec.fault.has_value() &&
                 exec.fault->error_name == probe.second,
             op + " preserves " + probe.second);
    }
  }
}

void test_runtime_map_get_or_set() {
  const sputnik::runtime::ExecutionResult exec = execute_emitted_init(
      "calls = 0\n"
      "values = {present: false, nullable: null}\n"
      "missing = values.get_or_set!(:missing, 7)\n"
      "present = values.get_or_set!(:present, 9)\n"
      "nullable = values.get_or_set!(:nullable, 10)\n"
      "lazy_first = values.get_or_set!(:lazy):\n"
      "  calls = calls + 1\n"
      "  11\n"
      "lazy_second = values.get_or_set!(:lazy):\n"
      "  calls = calls + 10\n"
      "  12\n"
      "values.get_or_set!(:group, []).push!(21)\n"
      "strict = StrictMap{name: 1}\n"
      "strict.get_or_set!(\"name\", 2)\n"
      "[missing, present, nullable, lazy_first, lazy_second, calls, "
      "values[:group][0], strict[:name], strict[\"name\"], strict.count]\n");
  expect(exec.ok(), "Map#get_or_set! probe should execute");
  expect(exec.value.is_list(), "Map#get_or_set! probe should return a list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> values =
      exec.value.as_list();
  expect(values != nullptr && values->items.size() == 10U,
         "Map#get_or_set! result shape");
  expect(values->items[0].is_integer() && values->items[0].as_integer() == 7,
         "missing key stores and returns eager default");
  expect(values->items[1].is_bool() && !values->items[1].as_bool(),
         "stored false is preserved");
  expect(values->items[2].is_null(), "stored null is preserved");
  expect(values->items[3].is_integer() && values->items[3].as_integer() == 11 &&
             values->items[4].is_integer() &&
             values->items[4].as_integer() == 11,
         "lazy default is stored and reused");
  expect(values->items[5].is_integer() && values->items[5].as_integer() == 1,
         "lazy block runs only for an absent key");
  expect(values->items[6].is_integer() && values->items[6].as_integer() == 21,
         "returned default supports left-to-right mutation chaining");
  expect(values->items[7].is_integer() && values->items[7].as_integer() == 1 &&
             values->items[8].is_integer() &&
             values->items[8].as_integer() == 2 &&
             values->items[9].is_integer() &&
             values->items[9].as_integer() == 2,
         "StrictMap preserves exact-key insertion semantics");
}

void test_runtime_watch_local_storage_replacement() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("x = 1\n"
                                                          "Kernel.watch(x)\n"
                                                          "x = 1\n"
                                                          "x = 2\n"
                                                          "x\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id, "watch local module init");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  const std::uint64_t world_epoch_before = world.world_epoch();
  const sputnik::runtime::ExecutionResult exec =
      world.execute(decoded.module.init.entry_code_id);
  expect(exec.ok(), "watch local module should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "watched local returns current value");
  expect(world.world_epoch() == world_epoch_before,
         "watch local does not mutate dispatch world epoch");
  expect(world.watch_epoch() == 3, "watch local updates watch epoch");
  expect(exec.watch_epoch == 3,
         "watch local bumps watch epoch only for events");
  expect(exec.watch_events.size() == 3, "watch local records three events");
  expect(exec.watch_events[0].kind == "watch.binding",
         "watch local records binding event");
  expect(exec.watch_events[0].target_name == "x",
         "watch binding event names local");
  expect(exec.watch_events[1].kind == "watch.write",
         "watched local same-value assignment records write event");
  expect(exec.watch_events[1].old_revision == 0 &&
             exec.watch_events[1].new_revision == 1,
         "watched local same-value write advances revision");
  expect(exec.watch_events[1].old_value.is_integer() &&
             exec.watch_events[1].old_value.as_integer() == 1,
         "watched local same-value write records old value");
  expect(exec.watch_events[1].new_value.is_integer() &&
             exec.watch_events[1].new_value.as_integer() == 1,
         "watched local same-value write records new value");
  expect(exec.watch_events[2].kind == "watch.write",
         "watched local assignment records write event");
  expect(exec.watch_events[2].old_revision == 1 &&
             exec.watch_events[2].new_revision == 2,
         "watched local write advances revision");
  expect(exec.watch_events[2].old_value.is_integer() &&
             exec.watch_events[2].old_value.as_integer() == 1,
         "watched local write records old value");
  expect(exec.watch_events[2].new_value.is_integer() &&
             exec.watch_events[2].new_value.as_integer() == 2,
         "watched local write records new value");

  const sputnik::runtime::ExecutionLocal *x_local =
      execution_local_by_name(exec, "x");
  expect(x_local != nullptr, "watched local appears in execution locals");
  expect(x_local->initialized, "watched local remains initialized");
  expect(x_local->watched, "execution local exposes watched storage");
  expect(x_local->watch_cell_id != 0, "execution local exposes watch cell id");
  expect(x_local->watch_revision == 2,
         "execution local exposes watch revision");
  expect(x_local->value.is_integer() && x_local->value.as_integer() == 2,
         "execution local exposes unwrapped watched value");
}

void test_iterator_block_watched_accumulator() {
  const auto emitted = emit_ok("total = 0\n"
                               "Kernel.watch(total)\n"
                               "3.times |i|: total += i\n"
                               "total\n");
  sputnik::runtime::RuntimeWorld world(emitted.module);
  const auto result = world.execute(emitted.module.init.entry_code_id);
  expect(result.ok() && result.value.is_integer() && result.value.as_integer() == 3,
         "watched iterator accumulator returns its final value");
  expect(result.watch_events.size() == 4, "one binding and one write per yield");
  for (unsigned i = 1; i <= 3; ++i) {
    const auto &event = result.watch_events[i];
    expect(event.kind == "watch.write" && event.new_revision == i &&
               event.new_value.is_integer() &&
               event.new_value.as_integer() == static_cast<int>(i * (i - 1) / 2),
           "iterator fallback preserves each observed mutation, including the zero add");
  }
}

void test_iterator_block_trace_and_step_budget() {
  using namespace sputnik::runtime;
  const auto emitted = emit_ok("def explode(x):\n"
                               "  raise ValueError(\"index trace\") if x == 21\n"
                               "  x\n"
                               "for x with_index i in [10, 20, 30]:\n"
                               "  explode(x + i)\n");
  const auto run = [&](std::int64_t budget) {
    RuntimeVmExecutionContext context;
    context.step_budget = budget;
    return execute_runtime_vm(emitted.module, std::move(context),
                              emitted.module.init.entry_code_id, {},
                              Value::null(), Value::null());
  };
  const auto optimized = run(0), stepped = run(2000);
  expect(optimized.fault && stepped.fault &&
             optimized.fault->error_name == "ValueError" &&
             optimized.fault->trace.size() >= 4 &&
             optimized.fault->trace_text == stepped.fault->trace_text,
         "indexed callback preserves adapter and user source positions");
  const auto sum = emit_ok("total = 0\n100.times |i|: total += i\ntotal\n");
  RuntimeVmExecutionContext limited;
  limited.step_budget = 50;
  const auto exhausted = execute_runtime_vm(sum.module, std::move(limited),
      sum.module.init.entry_code_id, {}, Value::null(), Value::null());
  expect(exhausted.fault && exhausted.fault->error_name == "BudgetError",
         "frameless-eligible integer blocks still consume the macro step budget");
}

void test_integer_callback_calls() {
  using namespace sputnik::runtime;
  const auto ordinary = execute_emitted_init(
      "total = 0\n"
      "callback = |unused|: total += 1\n"
      "callback([\"row\"])\ncallback(null)\ncallback(1.5)\n"
      "[[\"a\"], [\"b\"]].each(&callback)\n"
      "identity = |value|: value\n"
      "[total == 5, identity(1.5) == 1.5, identity(\"text\") == \"text\"]\n");
  expect(ordinary.ok() && ordinary.value.is_list(), "integer callback calls execute");
  for (const auto &check : ordinary.value.as_list()->items)
    expect(check.is_bool() && check.as_bool(), "unused arguments and used non-integer fallback");

  const auto emitted = emit_ok("total = 0\nKernel.watch(total)\n"
                               "callback = |unused|: total += 1\n"
                               "callback([1])\ncallback(null)\ntotal\n");
  RuntimeWorld world(emitted.module);
  const auto watched = world.execute(emitted.module.init.entry_code_id);
  expect(watched.ok() && watched.value.as_integer() == 2 &&
             watched.watch_events.size() == 3 &&
             watched.watch_events[2].new_revision == 2,
         "direct callback preserves watched capture writes");

  const auto overflow = execute_emitted_init(
      "total = 9223372036854775807\n"
      "callback = |unused|: total += 1\n"
      "try:\n  callback(null)\nrescue OverflowError:\n  null\ntotal\n");
  expect(overflow.ok() && overflow.value.is_integer() &&
             overflow.value.as_integer() == INT64_MAX,
         "overflow fallback does not commit a partial capture write");

  const auto sum = emit_ok("total = 0\ncallback = |unused|: total += 1\n"
                          "i = 0\nwhile i < 100:\n  callback(null)\n  i += 1\ntotal\n");
  RuntimeVmExecutionContext limited;
  limited.step_budget = 50;
  const auto exhausted = execute_runtime_vm(sum.module, std::move(limited),
      sum.module.init.entry_code_id, {}, Value::null(), Value::null());
  expect(exhausted.fault && exhausted.fault->error_name == "BudgetError",
         "direct integer callbacks obey the step budget");
}

void test_structured_callback_calls() {
  using namespace sputnik::runtime;
  const auto emitted = emit_ok(
      "calls = 0\ntotal = 0\nKernel.watch(calls)\nKernel.watch(total)\n"
      "callback = |row|:\n  calls += 1\n  total += row[0].length\n"
      "callback([\"😀é\"])\ncallback([\"abc\"])\n"
      "[calls, total]\n");
  RuntimeWorld world(emitted.module);
  const auto watched = world.execute(emitted.module.init.entry_code_id);
  expect(watched.ok() && watched.value.as_list()->items[0].as_integer() == 2 &&
             watched.value.as_list()->items[1].as_integer() == 5 &&
             watched.watch_events.size() == 6,
         "structured callbacks fall back for watched captures and preserve every write");
  const auto failure = execute_emitted_init(
      "calls = 0\ntotal = 0\n"
      "callback = |row|:\n  calls += 1\n  total += row[0].length\n"
      "callback([\"😀é\"])\n"
      "try:\n  callback([])\nrescue IndexError:\n  null\n"
      "[calls, total]\n");
  expect(failure.ok() && failure.value.as_list()->items[0].as_integer() == 2 &&
             failure.value.as_list()->items[1].as_integer() == 2,
         "speculation declines without committing captures before the ordinary error path");
  const auto budgeted = emit_ok("count = 0\n"
      "100.times |i|: count += [\"abc\"][0].length\ncount\n");
  RuntimeVmExecutionContext context; context.step_budget = 50;
  const auto stopped = execute_runtime_vm(budgeted.module, std::move(context),
      budgeted.module.init.entry_code_id, {}, Value::null(), Value::null());
  expect(stopped.fault && stopped.fault->error_name == "BudgetError",
         "structured callback still consumes the execution budget");
}

void test_owned_string_lifetime() {
  using namespace sputnik::runtime;
  std::weak_ptr<RuntimeHeapStringValue> weak;
  {
    Value text = Value::owned_string(std::string("a\0b", 3));
    auto exported = text.as_heap_string();
    weak = exported;
    Value copy = text;
    text.reset();
    expect(copy.is_heap_string() && copy.heap_string_ptr()->text == std::string("a\0b", 3),
           "coallocated string copies retain binary text");
    copy.reset();
    expect(!weak.expired() && exported->text.size() == 3,
           "exported alias owns string after the final Value release");
    exported.reset();
  }
  expect(weak.expired(), "coallocated string owner is reclaimed after the final alias");
  auto a = Value::owned_string("мир");
  auto b = Value::owned_string("мир");
  expect(value_equals(a,b), "coallocated strings preserve content equality");
}

void test_runtime_watch_stream_cursor_and_overflow() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("x = 1\n"
                                                          "Kernel.watch(x)\n"
                                                          "x = 1\n"
                                                          "x = 2\n"
                                                          "x\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));

  sputnik::runtime::RuntimeWorldOptions bounded_options;
  bounded_options.watch_event_capacity = 2U;
  sputnik::runtime::RuntimeWorld bounded(decoded.module, bounded_options);
  const sputnik::runtime::RuntimeWatchCursor before = bounded.watch_cursor();
  const sputnik::runtime::ExecutionResult bounded_exec =
      bounded.execute(decoded.module.init.entry_code_id);
  expect(bounded_exec.ok(), "bounded watch stream module should execute");
  expect(bounded_exec.watch_event_status ==
             sputnik::runtime::RuntimeWatchPollStatus::Overflow &&
             bounded_exec.watch_events.empty(),
         "execution result must report a lost run-local watch suffix");

  const sputnik::runtime::RuntimeWatchPollResult overflow =
      bounded.poll_watch_events(before);
  expect(overflow.status == sputnik::runtime::RuntimeWatchPollStatus::Overflow &&
             overflow.events.empty(),
         "a lagging cursor must report overflow without a partial batch");
  expect(overflow.requested_cursor.source == before.source &&
             overflow.requested_cursor.next_epoch == before.next_epoch,
         "a poll result must retain the exact cursor that observed its gap");
  expect(overflow.oldest_retained_epoch == 2U &&
             overflow.latest_epoch == 3U &&
             overflow.next_cursor.next_epoch == 4U,
         "overflow exposes retained bounds and a recovery cursor");
  const std::vector<sputnik::runtime::RuntimeWatchEvent> retained =
      bounded.watch_events();
  expect(retained.size() == 2U && retained.front().watch_epoch == 2U &&
             retained.back().watch_epoch == 3U,
         "bounded stream retains only its configured suffix");

  const sputnik::runtime::RuntimeWatchPollResult recovered =
      bounded.poll_watch_events(overflow.next_cursor);
  expect(recovered.ok() && recovered.events.empty(),
         "publishing the overflow recovery cursor acknowledges the gap");

  sputnik::runtime::RuntimeWorld replayable(decoded.module);
  const sputnik::runtime::RuntimeWatchCursor replay_start =
      replayable.watch_cursor();
  const sputnik::runtime::ExecutionResult replay_exec =
      replayable.execute(decoded.module.init.entry_code_id);
  expect(replay_exec.ok(), "replayable watch stream module should execute");
  const sputnik::runtime::RuntimeWatchPollResult first =
      replayable.poll_watch_events(replay_start, 1U);
  const sputnik::runtime::RuntimeWatchPollResult repeated =
      replayable.poll_watch_events(replay_start, 1U);
  expect(first.ok() && repeated.ok() && first.events.size() == 1U &&
             repeated.events.size() == 1U &&
             first.events.front().watch_epoch ==
                 repeated.events.front().watch_epoch &&
             first.next_cursor.next_epoch == 2U,
         "polling is read-only until the caller publishes its successor");
  expect(first.requested_cursor.source == replay_start.source &&
             first.requested_cursor.next_epoch == replay_start.next_epoch,
         "a successful poll is self-contained with its requested cursor");
  const sputnik::runtime::RuntimeWatchPollResult rest =
      replayable.poll_watch_events(first.next_cursor);
  expect(rest.ok() && rest.events.size() == 2U &&
             rest.requested_cursor.next_epoch ==
                 first.next_cursor.next_epoch &&
             rest.next_cursor.next_epoch == 4U,
         "a bounded poll successor resumes at the first unacknowledged event");
  expect(first.events.front().watch_world_id == first.source.world_id &&
             first.events.front().watch_generation == first.source.generation,
         "events carry their stream namespace");

  sputnik::runtime::RuntimeWatchCursor future = replay_start;
  future.next_epoch = replay_exec.watch_epoch + 2U;
  expect(replayable.poll_watch_events(future).status ==
             sputnik::runtime::RuntimeWatchPollStatus::InvalidCursor,
         "a cursor from the future is rejected explicitly");
  expect(replayable.poll_watch_events({}).status ==
             sputnik::runtime::RuntimeWatchPollStatus::InvalidCursor,
         "a structurally invalid cursor is not mistaken for another source");

  sputnik::runtime::RuntimeWorld independent(decoded.module);
  const sputnik::runtime::RuntimeWatchPollResult changed =
      independent.poll_watch_events(replay_start);
  expect(changed.status ==
             sputnik::runtime::RuntimeWatchPollStatus::SourceChanged &&
             changed.source.world_id != replay_start.source.world_id,
         "a cursor cannot be reused with an independent runtime world");

  const sputnik::bytecode::EmitResult handle_emit =
      emit_ok("x = 1\nKernel.watch(x)\n");
  std::atomic<unsigned> activity_calls{0U};
  sputnik::runtime::RuntimeWorldOptions activity_options;
  activity_options.watch_activity_notifier = [&activity_calls] {
    activity_calls.fetch_add(1U, std::memory_order_relaxed);
  };
  sputnik::runtime::RuntimeWorld handle_world(handle_emit.module,
                                            std::move(activity_options));
  const sputnik::runtime::ExecutionResult handle_exec =
      handle_world.execute(handle_emit.module.init.entry_code_id);
  expect(handle_exec.ok() && handle_exec.value.is_watch_handle(),
         "Kernel.watch should expose a host-visible watch handle");
  const sputnik::runtime::RuntimeWatchCursor host_write_start =
      handle_world.watch_cursor();
  const std::shared_ptr<sputnik::runtime::RuntimeWatchHandle> handle =
      handle_exec.value.as_watch_handle();
  expect(handle != nullptr && handle->cell() != nullptr,
         "watch handle should retain its backing cell");
  const unsigned calls_before_write = activity_calls.load();
  expect(calls_before_write != 0U,
         "watch registration must notify the world's activity hook");
  const sputnik::runtime::RuntimeWatchWriteResult host_write =
      handle->cell()->write(sputnik::runtime::Value::integer(9));
  const sputnik::runtime::RuntimeWatchPollResult host_events =
      handle_world.poll_watch_events(host_write_start);
  expect(host_write.changed && host_events.ok() &&
             host_events.events.size() == 1U &&
             host_events.events[0].kind == "watch.write" &&
             host_events.events[0].new_value.is_integer() &&
             host_events.events[0].new_value.as_integer() == 9,
         "a host write through a handle must enter the world event stream");
  expect(activity_calls.load() == calls_before_write + 1U,
         "host watch writes must use the same activity notification hook");
}

void test_runtime_watch_activity_hook_runs_after_publication_and_is_advisory() {
  using namespace sputnik::runtime;
  RuntimeWatchStream stream;
  const auto cursor = stream.tail_cursor();
  unsigned calls = 0U;
  stream.configure_activity_notifier([&] {
    ++calls;
    // A direct stream snapshot is safe only after record releases its mutex.
    // This callback must never enter RuntimeWorld or another watched source.
    const auto batch = stream.poll(cursor, 0U);
    expect(batch.ok() && batch.events.size() == 1U,
           "activity callback must see the completely published event");
    throw std::runtime_error("advisory callback failure");
  });
  const auto event = stream.record(RuntimeWatchEvent{});
  expect(calls == 1U && event.watch_epoch == 1U &&
             stream.poll(cursor, 0U).events.size() == 1U,
         "a throwing activity hook must not undo or fail event publication");
}

void test_runtime_watch_stream_wait_timeout_and_wakeup() {
  using namespace sputnik::runtime;
  auto stream = std::make_shared<RuntimeWatchStream>();
  const RuntimeWatchCursor cursor = stream->tail_cursor();

  const RuntimeWatchPollResult timeout =
      stream->wait(cursor, std::chrono::milliseconds(20), 0U);
  expect(timeout.ok() && timeout.timed_out && timeout.events.empty() &&
             timeout.requested_cursor.source == cursor.source &&
             timeout.requested_cursor.next_epoch == cursor.next_epoch &&
             timeout.next_cursor.source == cursor.source &&
             timeout.next_cursor.next_epoch == cursor.next_epoch,
         "watch wait timeout must preserve the unacknowledged cursor");

  std::mutex start_mutex;
  std::condition_variable start_condition;
  bool started = false;
  RuntimeWatchPollResult awakened;
  std::thread waiter([&] {
    {
      std::lock_guard<std::mutex> lock(start_mutex);
      started = true;
    }
    start_condition.notify_one();
    awakened = stream->wait(cursor, std::chrono::seconds(2), 1U);
  });
  {
    std::unique_lock<std::mutex> lock(start_mutex);
    expect(start_condition.wait_for(lock, std::chrono::seconds(2),
                                    [&] { return started; }),
           "watch waiter should start before its producer");
  }
  RuntimeWatchEvent event;
  event.kind = "watch.write";
  event.cell_id = 9U;
  event.new_revision = 1U;
  const RuntimeWatchEvent recorded = stream->record(std::move(event));
  waiter.join();

  expect(awakened.ok() && !awakened.timed_out &&
             awakened.events.size() == 1U &&
             awakened.events.front().watch_epoch == recorded.watch_epoch &&
             awakened.requested_cursor.source == cursor.source &&
             awakened.requested_cursor.next_epoch == cursor.next_epoch &&
             awakened.next_cursor.next_epoch == recorded.watch_epoch + 1U,
         "watch wait must not miss an event recorded around wait startup");

  const RuntimeWatchPollResult repeated =
      stream->wait(cursor, std::chrono::seconds(2), 1U);
  expect(repeated.ok() && !repeated.timed_out &&
             repeated.events.size() == 1U &&
             repeated.events.front().watch_epoch == recorded.watch_epoch,
         "watch wait is read-only until its successor is acknowledged");

  RuntimeWatchCursor invalid = cursor;
  invalid.next_epoch = recorded.watch_epoch + 2U;
  const RuntimeWatchPollResult rejected =
      stream->wait(invalid, std::chrono::seconds(2), 0U);
  expect(rejected.status == RuntimeWatchPollStatus::InvalidCursor &&
             !rejected.timed_out,
         "watch wait must reject a future cursor without sleeping");

  auto foreign_stream = std::make_shared<RuntimeWatchStream>();
  const RuntimeWatchPollResult changed =
      foreign_stream->wait(cursor, std::chrono::seconds(2), 0U);
  expect(changed.status == RuntimeWatchPollStatus::SourceChanged &&
             !changed.timed_out && changed.events.empty(),
         "watch wait must reject a foreign source without sleeping");

  auto bounded_stream = std::make_shared<RuntimeWatchStream>();
  bounded_stream->configure_capacity(1U);
  const RuntimeWatchCursor lagging = bounded_stream->tail_cursor();
  (void)bounded_stream->record(RuntimeWatchEvent{});
  (void)bounded_stream->record(RuntimeWatchEvent{});
  const RuntimeWatchPollResult overflow =
      bounded_stream->wait(lagging, std::chrono::seconds(2), 0U);
  expect(overflow.status == RuntimeWatchPollStatus::Overflow &&
             !overflow.timed_out && overflow.events.empty() &&
             overflow.requested_cursor.next_epoch == lagging.next_epoch &&
             overflow.oldest_retained_epoch == 2U &&
             overflow.latest_epoch == 2U &&
             overflow.next_cursor.next_epoch == 3U,
         "watch wait must surface overflow immediately without a suffix");
}

void test_runtime_watch_wait_large_timeout_does_not_overflow() {
  using namespace sputnik::runtime;
  using namespace std::chrono_literals;
  for (const auto timeout : {std::chrono::milliseconds(std::chrono::hours(2)),
                             std::chrono::milliseconds::max(),
                             std::chrono::milliseconds::max() / 2}) {
    auto stream = std::make_shared<RuntimeWatchStream>();
    const auto cursor = stream->tail_cursor();
    std::promise<void> started;
    auto start = started.get_future();
    std::promise<RuntimeWatchPollResult> completed;
    auto completion = completed.get_future();
    std::thread waiting([&] {
      started.set_value();
      completed.set_value(stream->wait(cursor, timeout, 0U));
    });
    expect(start.wait_for(1s) == std::future_status::ready,
           "large-timeout watch waiter should start");
    const bool stayed_waiting =
        completion.wait_for(20ms) == std::future_status::timeout;
    const auto event = stream->record(RuntimeWatchEvent{});
    expect(completion.wait_for(1s) == std::future_status::ready,
           "large-timeout watch waiter must wake after publication");
    const auto result = completion.get();
    waiting.join();
    expect(stayed_waiting && result.ok() && !result.timed_out &&
               result.events.size() == 1U &&
               result.events[0].watch_epoch == event.watch_epoch,
           "large watch timeouts must not overflow into immediate timeout");
  }
}

void test_runtime_world_watch_wait_does_not_hold_execution_lock() {
  using namespace sputnik::runtime;
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("x = 0\n"
              "def noop():\n"
              "  1\n"
              "Kernel.watch(x)\n");
  const sputnik::bytecode::BcMethod *noop =
      method_by_name(emit_result.module, "noop");
  expect(noop != nullptr, "watch wait lock test should emit noop");

  RuntimeWorld world(emit_result.module);
  const ExecutionResult initialized =
      world.execute(emit_result.module.init.entry_code_id);
  expect(initialized.ok() && initialized.value.is_watch_handle(),
         "watch wait lock test should return a host watch handle");
  const std::shared_ptr<RuntimeWatchHandle> handle =
      initialized.value.as_watch_handle();
  expect(handle != nullptr && handle->cell() != nullptr,
         "watch wait lock test should retain its watched cell");
  const RuntimeWatchCursor cursor = world.watch_cursor();

  std::mutex start_mutex;
  std::condition_variable start_condition;
  bool started = false;
  RuntimeWatchPollResult awakened;
  std::thread waiter([&] {
    {
      std::lock_guard<std::mutex> lock(start_mutex);
      started = true;
    }
    start_condition.notify_one();
    awakened =
        world.wait_watch_events(cursor, std::chrono::seconds(2), 1U);
  });
  {
    std::unique_lock<std::mutex> lock(start_mutex);
    expect(start_condition.wait_for(lock, std::chrono::seconds(2),
                                    [&] { return started; }),
           "world watch waiter should start before concurrent execution");
  }

  // execute() needs RuntimeWorld::execution_mutex. If wait_watch_events kept
  // that mutex while sleeping, this call could not reach the following host
  // write until the wait had already timed out.
  const ExecutionResult concurrent = world.execute(noop->entry_code_id);
  expect(concurrent.ok(),
         "world execution should proceed while a watch waiter is blocked");
  (void)handle->cell()->write(Value::integer(9));
  waiter.join();

  expect(awakened.ok() && !awakened.timed_out &&
             awakened.events.size() == 1U &&
             awakened.events.front().kind == "watch.write" &&
             awakened.events.front().new_value.is_integer() &&
             awakened.events.front().new_value.as_integer() == 9,
         "world wait must release execution lock and wake for a host write");
}

struct BlockingWatchEventProbe {
  explicit BlockingWatchEventProbe(
      std::shared_ptr<sputnik::runtime::RuntimeWatchStream> stream)
      : stream(std::move(stream)) {}

  void deliver(sputnik::runtime::RuntimeWatchEvent event) {
    const bool first = event.new_revision == 1U;
    if (first) {
      std::unique_lock<std::mutex> lock(mutex);
      first_callback_entered = true;
      condition.notify_all();
      condition.wait(lock, [this] { return release_first; });
      lock.unlock();
      (void)stream->record(std::move(event));
      return;
    }

    (void)stream->record(std::move(event));
    std::lock_guard<std::mutex> lock(mutex);
    second_callback_recorded = true;
    condition.notify_all();
  }

  bool wait_for_first_callback() {
    std::unique_lock<std::mutex> lock(mutex);
    return condition.wait_for(lock, std::chrono::seconds(2), [this] {
      return first_callback_entered;
    });
  }

  bool second_callback_arrives_before_release() {
    std::unique_lock<std::mutex> lock(mutex);
    // A serialized implementation legitimately keeps writer B outside this
    // callback, so a bounded watchdog is unavoidable. Callers first handshake
    // that B has started its write; 500 ms then distinguishes overtaking from
    // intentional blocking without making ordinary test completion unbounded.
    return condition.wait_for(lock, std::chrono::milliseconds(500), [this] {
      return second_callback_recorded;
    });
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex);
    release_first = true;
    condition.notify_all();
  }

  std::shared_ptr<sputnik::runtime::RuntimeWatchStream> stream;
  std::mutex mutex;
  std::condition_variable condition;
  bool first_callback_entered = false;
  bool second_callback_recorded = false;
  bool release_first = false;
};

void test_runtime_watch_binding_events_follow_mutation_order() {
  using namespace sputnik::runtime;
  auto stream = std::make_shared<RuntimeWatchStream>();
  BlockingWatchEventProbe probe(stream);
  RuntimeWatchCell cell(
      Value::integer(0), stream->allocate_cell_id(), "value",
      [&probe](RuntimeWatchEvent event) { probe.deliver(std::move(event)); });
  cell.enable_watch("value");

  RuntimeWatchWriteResult first;
  RuntimeWatchWriteResult second;
  std::thread first_writer(
      [&] { first = cell.write(Value::integer(1)); });
  expect(probe.wait_for_first_callback(),
         "first binding writer should reach its blocked event sink");
  std::atomic<bool> second_started{false};
  std::thread second_writer([&] {
    second_started.store(true, std::memory_order_release);
    second = cell.write(Value::integer(2));
  });
  expect(wait_for_condition(
             [&] { return second_started.load(std::memory_order_acquire); },
             std::chrono::seconds(2)),
         "second binding writer should start before the ordering watchdog");
  const bool overtook = probe.second_callback_arrives_before_release();
  probe.release();
  first_writer.join();
  second_writer.join();

  const std::vector<RuntimeWatchEvent> events = stream->events_snapshot();
  expect(!overtook && events.size() == 2U &&
             events[0].watch_epoch == 1U && events[0].old_revision == 0U &&
             events[0].new_revision == 1U &&
             events[1].watch_epoch == 2U && events[1].old_revision == 1U &&
             events[1].new_revision == 2U,
         "parallel binding event delivery must not overtake mutation order");
  const RuntimeWatchCellSnapshot snapshot = cell.snapshot();
  expect(first.changed && first.old_revision == 0U &&
             first.new_revision == 1U && second.changed &&
             second.old_revision == 1U && second.new_revision == 2U &&
             snapshot.revision == 2U && snapshot.value.is_integer() &&
             snapshot.value.as_integer() == 2,
         "serialized binding delivery must preserve write results and value");
}

void test_runtime_watch_ivar_events_follow_object_mutation_order() {
  using namespace sputnik::runtime;
  auto stream = std::make_shared<RuntimeWatchStream>();
  BlockingWatchEventProbe probe(stream);
  RuntimeWatchObjectState object(
      42U,
      [&probe](RuntimeWatchEvent event) { probe.deliver(std::move(event)); });
  object.subscribe_field("mass");

  RuntimeWatchIvarWriteResult first;
  RuntimeWatchIvarWriteResult second;
  std::thread first_writer([&] {
    first = object.write_field("mass", Value::integer(0), Value::integer(1));
  });
  expect(probe.wait_for_first_callback(),
         "first ivar writer should reach its blocked event sink");
  std::atomic<bool> second_started{false};
  std::thread second_writer([&] {
    second_started.store(true, std::memory_order_release);
    second = object.write_field("mass", Value::integer(1), Value::integer(2));
  });
  expect(wait_for_condition(
             [&] { return second_started.load(std::memory_order_acquire); },
             std::chrono::seconds(2)),
         "second ivar writer should start before the ordering watchdog");
  const bool overtook = probe.second_callback_arrives_before_release();
  probe.release();
  first_writer.join();
  second_writer.join();

  const std::vector<RuntimeWatchEvent> events = stream->events_snapshot();
  expect(!overtook && events.size() == 2U &&
             events[0].watch_epoch == 1U && events[0].old_revision == 0U &&
             events[0].new_revision == 1U &&
             events[0].old_object_revision == 0U &&
             events[0].new_object_revision == 1U &&
             events[1].watch_epoch == 2U && events[1].old_revision == 1U &&
             events[1].new_revision == 2U &&
             events[1].old_object_revision == 1U &&
             events[1].new_object_revision == 2U,
         "parallel ivar event delivery must follow global object revisions");
  const RuntimeWatchObjectStateSnapshot snapshot = object.snapshot();
  expect(first.changed && first.new_object_revision == 1U &&
             second.changed && second.new_object_revision == 2U &&
             snapshot.object_revision == 2U &&
             snapshot.field_revisions.at("mass") == 2U,
         "serialized ivar delivery must preserve field and object revisions");
}

void test_runtime_watch_binding_sink_may_reenter_same_cell() {
  using namespace sputnik::runtime;
  RuntimeWatchCell *cell_pointer = nullptr;
  std::vector<std::uint64_t> delivered;
  RuntimeWatchCell cell(
      Value::integer(0), 77U, "value",
      [&cell_pointer, &delivered](RuntimeWatchEvent event) {
        delivered.push_back(event.new_revision);
        if (event.new_revision == 1U) {
          expect(cell_pointer != nullptr,
                 "reentrant binding sink should have its cell pointer");
          (void)cell_pointer->write(Value::integer(2));
        }
      });
  cell_pointer = &cell;
  cell.enable_watch("value");
  const RuntimeWatchWriteResult outer = cell.write(Value::integer(1));
  const RuntimeWatchCellSnapshot snapshot = cell.snapshot();
  expect(outer.changed && delivered == std::vector<std::uint64_t>({1U, 2U}) &&
             snapshot.revision == 2U && snapshot.value.is_integer() &&
             snapshot.value.as_integer() == 2,
         "same-thread reentrant writes should retain revision invocation order");
}

void test_runtime_watch_ivar_sink_may_reenter_same_object() {
  using namespace sputnik::runtime;
  RuntimeWatchObjectState *object_pointer = nullptr;
  std::vector<std::uint64_t> delivered;
  RuntimeWatchObjectState object(
      88U, [&object_pointer, &delivered](RuntimeWatchEvent event) {
        delivered.push_back(event.new_object_revision);
        expect(object_pointer != nullptr,
               "reentrant ivar sink should have its object pointer");
        const RuntimeWatchObjectStateSnapshot during =
            object_pointer->snapshot();
        expect(during.object_revision >= event.new_object_revision,
               "ivar sink should read its already committed revision");
        if (event.new_object_revision == 1U) {
          (void)object_pointer->write_field(
              "mass", Value::integer(1), Value::integer(2));
        }
      });
  object_pointer = &object;
  object.subscribe_field("mass");
  const RuntimeWatchIvarWriteResult outer = object.write_field(
      "mass", Value::integer(0), Value::integer(1));
  const RuntimeWatchObjectStateSnapshot snapshot = object.snapshot();
  expect(outer.changed && delivered == std::vector<std::uint64_t>({1U, 2U}) &&
             snapshot.object_revision == 2U &&
             snapshot.field_revisions.at("mass") == 2U,
         "same-thread reentrant ivar writes should retain invocation order");
}

void test_runtime_watch_throwing_sink_commits_and_releases_delivery() {
  using namespace sputnik::runtime;
  std::vector<std::uint64_t> delivered;
  RuntimeWatchCell cell(
      Value::integer(0), 99U, "value",
      [&delivered](RuntimeWatchEvent event) {
        if (event.new_revision == 1U) {
          throw std::runtime_error("test sink failure");
        }
        delivered.push_back(event.new_revision);
      });
  cell.enable_watch("value");
  bool threw = false;
  try {
    (void)cell.write(Value::integer(1));
  } catch (const std::runtime_error &) {
    threw = true;
  }
  const RuntimeWatchCellSnapshot after_failure = cell.snapshot();
  const RuntimeWatchWriteResult recovered = cell.write(Value::integer(2));
  expect(threw && after_failure.revision == 1U &&
             after_failure.value.is_integer() &&
             after_failure.value.as_integer() == 1 && recovered.changed &&
             recovered.old_revision == 1U && recovered.new_revision == 2U &&
             delivered == std::vector<std::uint64_t>({2U}),
         "sink failure must keep its mutation and release delivery for retry");
}

void test_runtime_watch_parallel_task_bookkeeping() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok(
      "def watched(start):\n"
      "  value = start\n"
      "  Kernel.watch(value)\n"
      "  200.times:\n"
      "    value += 1\n"
      "  value\n"
      "first = task.spawn:\n"
      "  watched(0)\n"
      "second = task.spawn:\n"
      "  watched(1000)\n"
      "third = task.spawn:\n"
      "  watched(2000)\n"
      "fourth = task.spawn:\n"
      "  watched(3000)\n"
      "first.wait() + second.wait() + third.wait() + fourth.wait()\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id,
         "parallel watch module init");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  const sputnik::runtime::ExecutionResult exec =
      world.execute(decoded.module.init.entry_code_id);
  expect(exec.ok(), "parallel watched tasks should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 6800,
         "parallel watched tasks preserve task-local values");

  constexpr std::uint64_t kExpectedEvents = 4U * 201U;
  const std::vector<sputnik::runtime::RuntimeWatchEvent> events =
      world.watch_events();
  expect(world.watch_epoch() == kExpectedEvents &&
             events.size() == kExpectedEvents,
         "parallel watched tasks retain every event");
  expect(!events.empty() && events.front().watch_world_id != 0U &&
             events.front().watch_generation != 0U,
         "parallel watch events carry a valid source identity");
  for (std::size_t index = 0; index < events.size(); ++index) {
    expect(events[index].watch_epoch == index + 1U,
           "parallel watch epochs remain unique and ordered");
    expect(events[index].watch_world_id == events.front().watch_world_id &&
               events[index].watch_generation ==
                   events.front().watch_generation,
           "parallel watch writers share one source namespace");
  }
}

void test_runtime_sputnik_tasks_execute_without_global_interpreter_lock() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok(
      "from sync import Atomic\n"
      "def rendezvous(counter):\n"
      "  counter.update: _1 + 1\n"
      "  spins = 0\n"
      "  while counter.get < 2 and spins < 200000:\n"
      "    spins += 1\n"
      "  if counter.get == 2:\n"
      "    1\n"
      "  else:\n"
      "    0\n"
      "counter = Atomic.new(0)\n"
      "first = task.spawn:\n"
      "  rendezvous(counter)\n"
      "second = task.spawn:\n"
      "  rendezvous(counter)\n"
      "first.wait() + second.wait()\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id,
         "no-GIL rendezvous module init");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  const sputnik::runtime::ExecutionResult exec =
      world.execute(decoded.module.init.entry_code_id);
  expect(exec.ok(), "parallel Sputnik rendezvous should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "different Sputnik strands must make CPU progress concurrently");
}

void test_runtime_integer_specialized_op_preserves_watch_local_write() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.format_version = {1, 0};
  module.language_version = {1, 0};
  module.strings = {"x"};
  const std::uint32_t one_id = append_integer_const(&module, 1);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Module;
  code.reg_count = 2;
  code.local_layout.push_back({0, 0, 0, 0});
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {one_id, false}}});
  code.instructions.push_back(
      {Opcode::WatchLocal, {{1, false}, {0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::IAddK, {{0, false}, {0, false}, {one_id, false}}});
  code.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects.push_back(code);

  sputnik::runtime::RuntimeWorld world(module);
  const sputnik::runtime::ExecutionResult exec = world.execute(code.code_id);
  expect(exec.ok(), "watched integer add should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "watched integer add returns updated value");
  expect(exec.watch_events.size() == 2,
         "watched integer add records binding and write events");
  expect(exec.watch_events[1].kind == "watch.write",
         "watched integer add records write event");
  expect(exec.watch_events[1].target_name == "x",
         "watched integer add writes watched local");
  expect(exec.watch_events[1].new_value.is_integer() &&
             exec.watch_events[1].new_value.as_integer() == 2,
         "watched integer add records new value");
}

void test_runtime_compare_branch_preserves_debug_local() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.format_version = {1, 0};
  module.language_version = {1, 0};
  module.strings = {"cmp"};
  const std::uint32_t one_id = append_integer_const(&module, 1);
  const std::uint32_t two_id = append_integer_const(&module, 2);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Module;
  code.reg_count = 3;
  code.local_layout.push_back({0, 0, 0, 0});
  code.instructions.push_back({Opcode::LoadK, {{1, false}, {one_id, false}}});
  code.instructions.push_back({Opcode::LoadK, {{2, false}, {two_id, false}}});
  code.instructions.push_back(
      {Opcode::ILt, {{0, false}, {1, false}, {2, false}}});
  code.instructions.push_back({Opcode::JumpIfFalse, {{0, false}, {6, false}}});
  code.instructions.push_back({Opcode::LoadK, {{1, false}, {two_id, false}}});
  code.instructions.push_back({Opcode::Return, {{1, false}}});
  code.instructions.push_back({Opcode::LoadK, {{1, false}, {one_id, false}}});
  code.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects.push_back(code);

  sputnik::runtime::RuntimeWorld world(module);
  const sputnik::runtime::ExecutionResult exec = world.execute(code.code_id);
  expect(exec.ok(), "compare branch with debug local should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "compare branch should take true path");

  const sputnik::runtime::ExecutionLocal *cmp_local =
      execution_local_by_name(exec, "cmp");
  expect(cmp_local != nullptr, "compare local appears in execution locals");
  expect(cmp_local->initialized, "compare local remains initialized");
  expect(cmp_local->value.is_bool() && cmp_local->value.as_bool(),
         "compare local preserves boolean value");
}

void test_runtime_watch_capture_uses_shared_storage_cell() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.strings = {"x"};

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  Constant two;
  two.kind = ConstantKind::Integer;
  two.int_value = 2;
  module.const_pool = {one, two};

  BcCode outer;
  outer.code_id = 1;
  outer.kind = CodeKind::Method;
  outer.reg_count = 4;
  outer.local_layout.push_back({0, 0, 0, 0});
  outer.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  outer.instructions.push_back(
      {Opcode::MakeClosure,
       {{1, false}, {2, false}, {1, false}, {0, false}, {0, false}}});
  outer.instructions.push_back(
      {Opcode::WatchLocal, {{2, false}, {0, false}, {0, false}}});
  outer.instructions.push_back({Opcode::LoadK, {{0, false}, {1, false}}});
  outer.instructions.push_back({Opcode::Call,
                                {{3, false},
                                 {1, false},
                                 {0, false},
                                 {0, false},
                                 {-1, true},
                                 {0, false}}});
  outer.instructions.push_back({Opcode::Return, {{3, false}}});

  BcCode inner;
  inner.code_id = 2;
  inner.kind = CodeKind::Block;
  inner.reg_count = 1;
  inner.capture_layout.push_back({0, 0, 0, 0});
  inner.instructions.push_back({Opcode::LoadUpval, {{0, false}, {0, false}}});
  inner.instructions.push_back({Opcode::Return, {{0, false}}});

  module.code_objects = {outer, inner};

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1);
  expect(exec.ok(), "watch capture module should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "watched captured local is updated through shared storage");
  expect(exec.watch_epoch == 2, "watch capture updates watch epoch");
  expect(exec.watch_events.size() == 2, "watch capture records two events");
  expect(exec.watch_events[0].kind == "watch.binding",
         "watch capture records binding event");
  expect(exec.watch_events[1].kind == "watch.write",
         "watch capture records write event");
  expect(exec.watch_events[1].target_name == "x",
         "watch capture write event keeps binding name");
  expect(exec.watch_events[1].new_value.is_integer() &&
             exec.watch_events[1].new_value.as_integer() == 2,
         "watch capture write records updated value");
}

void test_runtime_watch_ivar_records_object_revision_events() {
  using namespace sputnik::bytecode;

  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Particle:\n"
              "  def observe():\n"
              "    Kernel.watch(@mass)\n"
              "    @mass = 1\n"
              "    @mass = 1\n"
              "    @mass\n"
              "\n"
              "def probe():\n"
              "  Particle().observe()\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(decoded.module, "probe");
  expect(probe != nullptr, "watch ivar probe method exists");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  const std::uint64_t world_epoch_before = world.world_epoch();
  const sputnik::runtime::ExecutionResult exec =
      world.execute(probe->entry_code_id);
  expect(exec.ok(), "watch ivar module should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 1,
         "watched ivar returns current value");
  expect(world.world_epoch() == world_epoch_before,
         "watch ivar does not mutate dispatch world epoch");
  expect(exec.watch_epoch == 3, "watch ivar updates watch epoch");
  expect(exec.watch_events.size() == 3, "watch ivar records three events");

  const sputnik::runtime::RuntimeWatchEvent &binding = exec.watch_events[0];
  expect(binding.kind == "watch.ivar", "watch ivar records binding event");
  expect(binding.target_name == "@mass" && binding.field_name == "mass",
         "watch ivar binding names field target");
  expect(binding.object_id != 0, "watch ivar binding exposes object id");
  expect(binding.old_revision == 0 && binding.new_revision == 0,
         "watch ivar binding starts field revision at zero");
  expect(binding.old_object_revision == 0 && binding.new_object_revision == 0,
         "watch ivar binding starts object revision at zero");

  const sputnik::runtime::RuntimeWatchEvent &first_write = exec.watch_events[1];
  expect(first_write.kind == "watch.ivar.write",
         "watched ivar assignment records write event");
  expect(first_write.object_id == binding.object_id,
         "watched ivar write keeps object id");
  expect(first_write.old_revision == 0 && first_write.new_revision == 1,
         "watched ivar first write advances field revision");
  expect(first_write.old_object_revision == 0 &&
             first_write.new_object_revision == 1,
         "watched ivar first write advances object revision");
  expect(first_write.old_value.is_null(),
         "watched ivar first write records null old value");
  expect(first_write.new_value.is_integer() &&
             first_write.new_value.as_integer() == 1,
         "watched ivar first write records new value");

  const sputnik::runtime::RuntimeWatchEvent &second_write = exec.watch_events[2];
  expect(second_write.kind == "watch.ivar.write",
         "watched ivar same-value assignment records write event");
  expect(second_write.old_revision == 1 && second_write.new_revision == 2,
         "watched ivar same-value write advances field revision");
  expect(second_write.old_object_revision == 1 &&
             second_write.new_object_revision == 2,
         "watched ivar same-value write advances object revision");
  expect(second_write.old_value.is_integer() &&
             second_write.old_value.as_integer() == 1,
         "watched ivar same-value write records old value");
  expect(second_write.new_value.is_integer() &&
             second_write.new_value.as_integer() == 1,
         "watched ivar same-value write records new value");

  BcModule failed_module;
  failed_module.symbols = {"mass"};
  Constant two;
  two.kind = ConstantKind::Integer;
  two.int_value = 2;
  failed_module.const_pool = {two};

  BcCode failed;
  failed.code_id = 1;
  failed.kind = CodeKind::Method;
  failed.reg_count = 4;
  failed.instructions.push_back({Opcode::LoadSelf, {{1, false}}});
  failed.instructions.push_back(
      {Opcode::WatchIvar,
       {{2, false}, {1, false}, {0, false}, {0, false}, {0, false}}});
  failed.instructions.push_back({Opcode::ObjDealloc, {{3, false}, {1, false}}});
  failed.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  failed.instructions.push_back(
      {Opcode::StoreIvar, {{1, false}, {0, false}, {0, false}, {1, false}}});
  failed.instructions.push_back({Opcode::Return, {{0, false}}});
  failed_module.code_objects.push_back(failed);

  auto failed_instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  failed_instance->class_index = 0;
  sputnik::runtime::RuntimeWorld failed_world(failed_module);
  const sputnik::runtime::ExecutionResult failed_exec = failed_world.execute(
      1, {}, sputnik::runtime::Value::instance(failed_instance));
  expect(!failed_exec.ok(), "failed watched ivar write should fault");
  expect(failed_exec.watch_events.size() == 1,
         "failed watched ivar write should not publish write event");
  expect(failed_exec.watch_events[0].kind == "watch.ivar",
         "failed watched ivar write keeps only binding event");
}

void test_runtime_dependency_capture_records_binding_reads() {
  const sputnik::bytecode::EmitResult emit_result = emit_ok("x = 1\n"
                                                          "Kernel.watch(x)\n"
                                                          "x\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  expect(decoded.module.init.has_entry_code_id,
         "dependency capture module init exists");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  const sputnik::runtime::RuntimeWatchStreamIdentity source =
      world.watch_cursor().source;
  const std::uint64_t watch_epoch_before = world.watch_epoch();
  world.begin_dependency_capture(42);
  const sputnik::runtime::ExecutionResult exec =
      world.execute(decoded.module.init.entry_code_id);
  expect(exec.ok(), "dependency capture binding module should execute");

  const sputnik::runtime::RuntimeDependencySet active =
      world.dependency_capture_snapshot();
  expect(active.notebook_cell_id == 42 && active.source == source,
         "active dependency capture keeps notebook cell id");
  expect(active.dependencies.size() == 1,
         "active dependency capture deduplicates binding reads");

  const sputnik::runtime::RuntimeDependencySet deps =
      world.end_dependency_capture();
  expect(deps.notebook_cell_id == 42 && deps.source == source,
         "ended dependency capture returns notebook cell id");
  expect(deps.dependencies.size() == 1,
         "ended dependency capture returns one binding dependency");
  const sputnik::runtime::RuntimeDependency *binding =
      dependency_by_kind(deps, sputnik::runtime::RuntimeDependencyKind::Binding);
  expect(binding != nullptr, "dependency capture exposes binding dependency");
  expect(binding->cell_id == exec.watch_events[0].cell_id,
         "binding dependency uses watch cell id");
  expect(binding->target_name == "x", "binding dependency keeps target name");
  expect(binding->revision == 0, "binding dependency records current revision");
  expect(binding->object_id == 0 && binding->field_name.empty(),
         "binding dependency does not set object fields");
  expect(world.watch_epoch() == watch_epoch_before + 1,
         "dependency capture itself does not publish watch events");
  expect(world.dependency_capture_snapshot().dependencies.empty(),
         "dependency capture snapshot is empty after end");
}

void test_runtime_dependency_capture_deduplicates_repeated_binding_reads() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.strings = {"x"};

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool = {one};

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Module;
  code.reg_count = 3;
  code.local_layout.push_back({0, 0, 0, 0});
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::WatchLocal, {{1, false}, {0, false}, {0, false}}});
  code.instructions.push_back({Opcode::Move, {{2, false}, {0, false}}});
  code.instructions.push_back({Opcode::Move, {{2, false}, {0, false}}});
  code.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects.push_back(code);

  sputnik::runtime::RuntimeWorld world(module);
  world.begin_dependency_capture(7);
  const sputnik::runtime::ExecutionResult exec = world.execute(1);
  expect(exec.ok(), "repeated binding dependency module should execute");
  const sputnik::runtime::RuntimeDependencySet deps =
      world.end_dependency_capture();
  expect(deps.notebook_cell_id == 7,
         "repeated binding capture keeps notebook cell id");
  expect(deps.dependencies.size() == 1,
         "repeated binding reads are captured once");
  expect(deps.dependencies[0].kind ==
             sputnik::runtime::RuntimeDependencyKind::Binding,
         "repeated dependency is a binding dependency");
  expect(deps.dependencies[0].cell_id == exec.watch_events[0].cell_id,
         "deduplicated dependency keeps binding id");
}

void test_runtime_dependency_capture_records_nested_ivar_reads() {
  const sputnik::bytecode::EmitResult emit_result =
      emit_ok("class Particle:\n"
              "  def observe():\n"
              "    Kernel.watch(@mass)\n"
              "    @mass = 7\n"
              "    @mass\n"
              "\n"
              "def probe():\n"
              "  Particle().observe()\n");
  const sputnik::bytecode::DecodeResult decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(emit_result.module));
  expect(decoded.ok(), sputnik::bytecode::verify_errors_to_json(decoded.errors));
  const sputnik::bytecode::BcMethod *probe =
      method_by_name(decoded.module, "probe");
  expect(probe != nullptr, "dependency capture ivar probe method exists");

  sputnik::runtime::RuntimeWorld world(decoded.module);
  world.begin_dependency_capture(99);
  const sputnik::runtime::ExecutionResult exec =
      world.execute(probe->entry_code_id);
  expect(exec.ok(), "dependency capture ivar module should execute");
  expect(exec.value.is_integer() && exec.value.as_integer() == 7,
         "dependency capture ivar returns watched field value");
  const sputnik::runtime::RuntimeDependencySet deps =
      world.end_dependency_capture();
  expect(deps.notebook_cell_id == 99,
         "ivar dependency capture keeps notebook cell id");
  expect(deps.dependencies.size() == 1,
         "ivar dependency capture records one field dependency");

  const sputnik::runtime::RuntimeDependency *ivar =
      dependency_by_kind(deps, sputnik::runtime::RuntimeDependencyKind::Ivar);
  expect(ivar != nullptr, "dependency capture exposes ivar dependency");
  expect(ivar->object_id == exec.watch_events[0].object_id,
         "ivar dependency uses watch object id");
  expect(ivar->target_name == "@mass" && ivar->field_name == "mass",
         "ivar dependency keeps field target");
  expect(ivar->revision == 1 && ivar->object_revision == 1,
         "ivar dependency records current field and object revisions");
  expect(ivar->cell_id == 0, "ivar dependency does not set binding cell id");
}

void test_runtime_sequence_collections_contract() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"lazy",  "map",      "select", "reduce", "+",
                    ">",     "flat_map", "group",  "count",  "find",
                    "first", "to_array", "any?",   "all?",   "none?",
                    "low",   "high"};

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  Constant low;
  low.kind = ConstantKind::SymbolRef;
  low.ref_id = symbol_id_or_die(module, "low");
  Constant high;
  high.kind = ConstantKind::SymbolRef;
  high.ref_id = symbol_id_or_die(module, "high");
  module.const_pool = {one, low, high};

  BcCode chain;
  chain.code_id = 1;
  chain.kind = CodeKind::Method;
  chain.reg_count = 8;
  chain.instructions.push_back(
      send_instr(4, 0, symbol_id_or_die(module, "lazy")));
  chain.instructions.push_back(
      send_instr(5, 4, symbol_id_or_die(module, "map"), {}, 1, 1));
  chain.instructions.push_back(
      send_instr(6, 5, symbol_id_or_die(module, "select"), {}, 2, 2));
  chain.instructions.push_back(
      send_instr(7, 6, symbol_id_or_die(module, "reduce"), {}, 3, 3));
  chain.instructions.push_back({Opcode::Return, {{7, false}}});

  BcCode empty_reduce;
  empty_reduce.code_id = 2;
  empty_reduce.kind = CodeKind::Method;
  empty_reduce.reg_count = 3;
  empty_reduce.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "reduce"), {}, 1));
  empty_reduce.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode flat_map;
  flat_map.code_id = 3;
  flat_map.kind = CodeKind::Method;
  flat_map.reg_count = 3;
  flat_map.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "flat_map"), {}, 1));
  flat_map.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode group_by;
  group_by.code_id = 4;
  group_by.kind = CodeKind::Method;
  group_by.reg_count = 3;
  group_by.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "group"), {}, 1));
  group_by.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode count_find;
  count_find.code_id = 5;
  count_find.kind = CodeKind::Method;
  count_find.reg_count = 5;
  count_find.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "count"), {}, 1));
  count_find.instructions.push_back(
      send_instr(3, 0, symbol_id_or_die(module, "find"), {}, 1));
  count_find.instructions.push_back(
      {Opcode::MakeList, {{4, false}, {2, false}, {2, false}}});
  count_find.instructions.push_back({Opcode::Return, {{4, false}}});

  BcCode reduce_init;
  reduce_init.code_id = 6;
  reduce_init.kind = CodeKind::Method;
  reduce_init.reg_count = 4;
  reduce_init.instructions.push_back({Opcode::LoadK, {{2, false}, {0, false}}});
  reduce_init.instructions.push_back(
      send_instr(3, 0, symbol_id_or_die(module, "reduce"), {2}, 1));
  reduce_init.instructions.push_back({Opcode::Return, {{3, false}}});

  BcCode shape_probe;
  shape_probe.code_id = 7;
  shape_probe.kind = CodeKind::Method;
  shape_probe.reg_count = 11;
  shape_probe.instructions.push_back({Opcode::LoadK, {{2, false}, {0, false}}});
  shape_probe.instructions.push_back(
      send_instr(3, 0, symbol_id_or_die(module, "first")));
  shape_probe.instructions.push_back(
      send_instr(4, 0, symbol_id_or_die(module, "first"), {2}));
  shape_probe.instructions.push_back(
      send_instr(5, 0, symbol_id_or_die(module, "to_array")));
  shape_probe.instructions.push_back(
      send_instr(6, 0, symbol_id_or_die(module, "any?")));
  shape_probe.instructions.push_back(
      send_instr(7, 0, symbol_id_or_die(module, "all?")));
  shape_probe.instructions.push_back(
      send_instr(8, 0, symbol_id_or_die(module, "none?")));
  shape_probe.instructions.push_back(
      {Opcode::MakeList, {{9, false}, {3, false}, {6, false}}});
  shape_probe.instructions.push_back({Opcode::Return, {{9, false}}});

  BcCode inc;
  inc.code_id = 10;
  inc.kind = CodeKind::Block;
  inc.reg_count = 3;
  inc.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  inc.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "+"), {1}));
  inc.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode gt_one;
  gt_one.code_id = 11;
  gt_one.kind = CodeKind::Block;
  gt_one.reg_count = 3;
  gt_one.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  gt_one.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, ">"), {1}));
  gt_one.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode add;
  add.code_id = 12;
  add.kind = CodeKind::Block;
  add.reg_count = 3;
  add.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "+"), {1}));
  add.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode pairify;
  pairify.code_id = 13;
  pairify.kind = CodeKind::Block;
  pairify.reg_count = 3;
  pairify.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  pairify.instructions.push_back(
      send_instr(1, 0, symbol_id_or_die(module, "+"), {1}));
  pairify.instructions.push_back(
      {Opcode::MakeList, {{2, false}, {0, false}, {2, false}}});
  pairify.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode low_high_key;
  low_high_key.code_id = 14;
  low_high_key.kind = CodeKind::Block;
  low_high_key.reg_count = 5;
  low_high_key.instructions.push_back(
      {Opcode::LoadK, {{1, false}, {0, false}}});
  low_high_key.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, ">"), {1}));
  low_high_key.instructions.push_back(
      {Opcode::JumpIfFalse, {{2, false}, {5, false}}});
  low_high_key.instructions.push_back(
      {Opcode::LoadK, {{3, false}, {2, false}}});
  low_high_key.instructions.push_back({Opcode::Return, {{3, false}}});
  low_high_key.instructions.push_back(
      {Opcode::LoadK, {{4, false}, {1, false}}});
  low_high_key.instructions.push_back({Opcode::Return, {{4, false}}});

  module.code_objects = {chain,      empty_reduce, flat_map,    group_by,
                         count_find, reduce_init,  shape_probe, inc,
                         gt_one,     add,          pairify,     low_high_key};

  const sputnik::runtime::Value source = sputnik::runtime::make_list_value(
      {sputnik::runtime::Value::integer(0), sputnik::runtime::Value::integer(1),
       sputnik::runtime::Value::integer(2)});
  const sputnik::runtime::ExecutionResult chained = sputnik::runtime::execute_code(
      module, 1,
      {source, make_closure_value(10), make_closure_value(11),
       make_closure_value(12)});
  expect(chained.ok(), "lazy/map/select/reduce chain should execute");
  expect(chained.value.is_integer() && chained.value.as_integer() == 5,
         "lazy/map/select/reduce should produce deterministic eager result");

  const sputnik::runtime::ExecutionResult empty = sputnik::runtime::execute_code(
      module, 2, {sputnik::runtime::make_list_value({}), make_closure_value(12)});
  expect(!empty.ok() && empty.fault.has_value() &&
             empty.fault->error_name == "EmptyCollectionError",
         "empty reduce without init should raise EmptyCollectionError");

  const sputnik::runtime::ExecutionResult flattened =
      sputnik::runtime::execute_code(
          module, 3,
          {sputnik::runtime::make_list_value({sputnik::runtime::Value::integer(1),
                                            sputnik::runtime::Value::integer(2)}),
           make_closure_value(13)});
  expect(flattened.ok(), "flat_map should execute");
  expect_integer_list(flattened.value, {1, 2, 2, 3}, "flat_map");

  const sputnik::runtime::ExecutionResult counted =
      sputnik::runtime::execute_code(module, 5, {source, make_closure_value(11)});
  expect(counted.ok(), "count/find should execute");
  expect_integer_list(counted.value, {1, 2}, "count/find");

  const sputnik::runtime::ExecutionResult reduced_with_init =
      sputnik::runtime::execute_code(module, 6, {source, make_closure_value(12)});
  expect(reduced_with_init.ok() && reduced_with_init.value.is_integer() &&
             reduced_with_init.value.as_integer() == 4,
         "reduce(init) should start from explicit accumulator");

  const sputnik::runtime::ExecutionResult shaped =
      sputnik::runtime::execute_code(module, 7, {source});
  expect(shaped.ok() && shaped.value.is_list(),
         "first/to_a/predicate probe should execute");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> shape_parts =
      shaped.value.as_list();
  expect(shape_parts != nullptr && shape_parts->items.size() == 6,
         "first/to_a/predicate probe shape");
  expect(shape_parts->items[0].is_integer() &&
             shape_parts->items[0].as_integer() == 0,
         "first should return first item");
  expect_integer_list(shape_parts->items[1], {0}, "first(count)");
  expect_integer_list(shape_parts->items[2], {0, 1, 2}, "to_array");
  expect(shape_parts->items[3].is_bool() && shape_parts->items[3].as_bool(),
         "any? should see truthy items");
  expect(shape_parts->items[4].is_bool() && shape_parts->items[4].as_bool(),
         "all? should see all truthy items");
  expect(shape_parts->items[5].is_bool() && !shape_parts->items[5].as_bool(),
         "none? should reject truthy items");

  const sputnik::runtime::ExecutionResult grouped =
      sputnik::runtime::execute_code(module, 4, {source, make_closure_value(14)});
  expect(grouped.ok(), "group_by should execute");
  expect(grouped.value.is_map(), "group_by should return map");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::MapValue> groups =
      grouped.value.as_map();
  expect(groups != nullptr && groups->entries.size() == 2,
         "group_by should preserve first-key ordering");
  expect(groups->entries[0].symbol_id == symbol_id_or_die(module, "low"),
         "group_by low key first");
  expect_integer_list(groups->entries[0].value, {0, 1}, "group_by low");
  expect(groups->entries[1].symbol_id == symbol_id_or_die(module, "high"),
         "group_by high key second");
  expect_integer_list(groups->entries[1].value, {2}, "group_by high");
}

void test_runtime_map_collections_contract() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"keys",
                    "values",
                    "entries",
                    "select",
                    "reject",
                    "map",
                    "transformed_values",
                    "each",
                    "+",
                    ">",
                    "alpha",
                    "beta"};

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool = {one};

  BcCode probe;
  probe.code_id = 1;
  probe.kind = CodeKind::Method;
  probe.reg_count = 12;
  probe.instructions.push_back(
      send_instr(4, 0, symbol_id_or_die(module, "keys")));
  probe.instructions.push_back(
      send_instr(5, 0, symbol_id_or_die(module, "values")));
  probe.instructions.push_back(
      send_instr(6, 0, symbol_id_or_die(module, "entries")));
  probe.instructions.push_back(
      send_instr(7, 0, symbol_id_or_die(module, "select"), {}, 1));
  probe.instructions.push_back(
      send_instr(8, 0, symbol_id_or_die(module, "reject"), {}, 1));
  probe.instructions.push_back(
      send_instr(9, 0, symbol_id_or_die(module, "transformed_values"), {}, 2));
  probe.instructions.push_back(
      send_instr(10, 0, symbol_id_or_die(module, "map"), {}, 3));
  probe.instructions.push_back(
      {Opcode::MakeList, {{11, false}, {4, false}, {7, false}}});
  probe.instructions.push_back({Opcode::Return, {{11, false}}});

  BcCode each_probe;
  each_probe.code_id = 2;
  each_probe.kind = CodeKind::Method;
  each_probe.reg_count = 3;
  each_probe.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "each"), {}, 1));
  each_probe.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode map_value_gt_one;
  map_value_gt_one.code_id = 20;
  map_value_gt_one.kind = CodeKind::Block;
  map_value_gt_one.reg_count = 4;
  map_value_gt_one.instructions.push_back(
      {Opcode::LoadK, {{2, false}, {0, false}}});
  map_value_gt_one.instructions.push_back(
      send_instr(3, 1, symbol_id_or_die(module, ">"), {2}));
  map_value_gt_one.instructions.push_back({Opcode::Return, {{3, false}}});

  BcCode inc_value;
  inc_value.code_id = 21;
  inc_value.kind = CodeKind::Block;
  inc_value.reg_count = 3;
  inc_value.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  inc_value.instructions.push_back(
      send_instr(2, 0, symbol_id_or_die(module, "+"), {1}));
  inc_value.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode map_pair_value;
  map_pair_value.code_id = 22;
  map_pair_value.kind = CodeKind::Block;
  map_pair_value.reg_count = 4;
  map_pair_value.instructions.push_back(
      {Opcode::LoadK, {{2, false}, {0, false}}});
  map_pair_value.instructions.push_back(
      send_instr(3, 1, symbol_id_or_die(module, "+"), {2}));
  map_pair_value.instructions.push_back({Opcode::Return, {{3, false}}});

  module.code_objects = {probe, each_probe, map_value_gt_one, inc_value,
                         map_pair_value};

  const sputnik::runtime::Value map =
      make_symbol_map(module, {{"alpha", sputnik::runtime::Value::integer(1)},
                               {"beta", sputnik::runtime::Value::integer(2)}});
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1,
      {map, make_closure_value(20), make_closure_value(21),
       make_closure_value(22)});
  expect(exec.ok(), "map collections probe should execute");
  expect(exec.value.is_list(), "map collections probe should return list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> parts =
      exec.value.as_list();
  expect(parts != nullptr && parts->items.size() == 7,
         "map collections probe should return seven parts");
  expect(parts->items[0].is_list() &&
             parts->items[0].as_list()->items[0].as_symbol().symbol_id ==
                 symbol_id_or_die(module, "alpha") &&
             parts->items[0].as_list()->items[1].as_symbol().symbol_id ==
                 symbol_id_or_die(module, "beta"),
         "Map#keys should preserve entry order");
  expect_integer_list(parts->items[1], {1, 2}, "Map#values");
  expect(parts->items[2].is_list() &&
             parts->items[2].as_list()->items.size() == 2 &&
             parts->items[2].as_list()->items[0].is_tuple(),
         "Map#entries should return key/value tuples");
  expect(parts->items[3].is_map() &&
             parts->items[3].as_map()->entries.size() == 1 &&
             parts->items[3].as_map()->entries[0].symbol_id ==
                 symbol_id_or_die(module, "beta"),
         "Map#select should keep matching entries in order");
  expect(parts->items[4].is_map() &&
             parts->items[4].as_map()->entries.size() == 1 &&
             parts->items[4].as_map()->entries[0].symbol_id ==
                 symbol_id_or_die(module, "alpha"),
         "Map#reject should keep non-matching entries in order");
  expect(parts->items[5].is_map() &&
             parts->items[5].as_map()->entries[0].value.as_integer() == 2 &&
             parts->items[5].as_map()->entries[1].value.as_integer() == 3,
         "Map#transformed_values should preserve keys and transform values");
  expect_integer_list(parts->items[6], {2, 3}, "Map#map");

  const sputnik::runtime::ExecutionResult each =
      sputnik::runtime::execute_code(module, 2, {map, make_closure_value(22)});
  expect(each.ok() && each.value.is_map() &&
             each.value.as_map() == map.as_map(),
         "Map#each should return the receiver after visiting entries");
}

void test_runtime_collection_freeze_surface() {
  const sputnik::runtime::ExecutionResult map = execute_emitted_init(
      "value = {a: 1}\n"
      "value.freeze()\n"
      "value.store!(:b, 2)\n");
  expect(!map.ok() && map.fault.has_value() &&
             map.fault->error_name == "FrozenError",
         "Map#freeze should reject mutation");

  const sputnik::runtime::ExecutionResult list = execute_emitted_init(
      "value = [1]\n"
      "value.freeze()\n"
      "value.push!(2)\n");
  expect(!list.ok() && list.fault.has_value() &&
             list.fault->error_name == "FrozenError",
         "List#freeze should reject mutation");

  const sputnik::runtime::ExecutionResult set = execute_emitted_init(
      "value = {1}\n"
      "value.freeze()\n"
      "value.add!(2)\n");
  expect(!set.ok() && set.fault.has_value() &&
             set.fault->error_name == "FrozenError",
         "Set#freeze should reject mutation");

  const sputnik::runtime::ExecutionResult tuple = execute_emitted_init(
      "value = (1, 2)\n"
      "value.freeze() == value\n");
  expect(tuple.ok() && tuple.value.is_bool() && tuple.value.as_bool(),
         "Tuple#freeze should return the immutable receiver");
}

void test_manual_instance_send_dispatch() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Particle", "mass"};
  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  BcClass klass;
  klass.class_name_sym_id = 0;
  klass.method_range_start = 0;
  klass.method_range_count = 1;
  module.classes.push_back(klass);

  BcMethod method;
  method.selector_sym_id = 1;
  method.owner_dispatch_ref = 0;
  method.signature_blob_id = 0;
  method.entry_code_id = 2;
  method.flags = 1;
  module.methods.push_back(method);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back({Opcode::Send,
                                 {{1, false},
                                  {0, false},
                                  {1, false},
                                  {0, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 2;
  body.instructions.push_back({Opcode::LoadSelf, {{0, false}}});
  body.instructions.push_back(
      {Opcode::LoadIvar, {{1, false}, {0, false}, {1, false}, {0, false}}});
  body.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {caller, body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->ivars["mass"] = sputnik::runtime::Value::integer(11);

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(exec.ok(), "instance send dispatch failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 11,
         "instance send should dispatch to local method table");
}

void test_manual_store_and_load_ivar() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"mass"};

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 3;
  code.instructions.push_back({Opcode::LoadSelf, {{1, false}}});
  code.instructions.push_back(
      {Opcode::StoreIvar, {{1, false}, {0, false}, {0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::LoadIvar, {{2, false}, {1, false}, {0, false}, {0, false}}});
  code.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects.push_back(code);

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::integer(17)},
      sputnik::runtime::Value::instance(instance));
  expect(exec.ok(), "ivar store/load execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 17,
         "ivar load should return stored value");
  expect(instance->ivars.count("mass") == 1,
         "ivar slot should be materialized");
  expect(instance->ivars.at("mass").is_integer() &&
             instance->ivars.at("mass").as_integer() == 17,
         "ivar map should contain stored integer");
}

void test_manual_store_and_load_cvar() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"ρ"};
  module.classes.push_back(BcClass{});

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 3;
  code.instructions.push_back({Opcode::LoadSelf, {{1, false}}});
  code.instructions.push_back(
      {Opcode::StoreCvar, {{1, false}, {0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::LoadCvar, {{2, false}, {1, false}, {0, false}}});
  code.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects.push_back(code);

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::integer(19)},
      sputnik::runtime::Value::class_object(0));
  expect(exec.ok(), "cvar store/load execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 19,
         "cvar load should return stored value");
}

void test_manual_multi_segment_lookup_const() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"physics", "Particle"};

  Constant particle_path;
  particle_path.kind = ConstantKind::Path;
  particle_path.items = {0, 1};
  module.const_pool.push_back(particle_path);

  BcClass particle;
  particle.class_name_sym_id = 1;
  module.classes.push_back(particle);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 1;
  code.instructions.push_back({Opcode::LookupConst, {{0, false}, {0, false}}});
  code.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects.push_back(code);

  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1);
  expect(exec.ok(), "multi-segment LOOKUP_CONST failed");
  expect(exec.value.is_class_object() &&
             exec.value.as_class_object().class_index == 0,
         "multi-segment LOOKUP_CONST should resolve class leaf");
}

std::function<void()> lookup_const_probe_mutation;

sputnik::runtime::SendStatus
lookup_const_probe_handler(sputnik::runtime::NativeStdlibCall &call) {
  expect(call.selector == "mutate", "lookup probe calls its mutation boundary");
  lookup_const_probe_mutation();
  *call.out = sputnik::runtime::Value::null();
  return sputnik::runtime::SendStatus::Matched;
}

sputnik::runtime::ExecutionResult execute_lookup_const_probe(
    const std::vector<std::string> &path,
    sputnik::runtime::RuntimeVmExecutionContext context,
    std::function<void()> mutation, bool add_class = false) {
  using namespace sputnik::bytecode;
  using namespace sputnik::runtime;
  BcModule module;
  module.symbols = path;
  module.symbols.push_back("mutate");
  Constant constant;
  constant.kind = ConstantKind::Path;
  for (std::uint32_t i = 0; i < path.size(); ++i) {
    constant.items.push_back(i);
  }
  module.const_pool.push_back(constant);
  if (add_class) {
    BcClass klass;
    klass.class_name_sym_id = 0;
    module.classes.push_back(klass);
  }
  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 5;
  code.instructions = {
      {Opcode::LookupConst, {{1, false}, {0, false}}},
      {Opcode::Send, {{4, false}, {0, false},
                     {static_cast<std::int64_t>(path.size()), false},
                     {0, false}, {0, false}, {-1, true}, {0, false}}},
      {Opcode::LookupConst, {{2, false}, {0, false}}},
      {Opcode::LookupConst, {{3, false}, {0, false}}},
      {Opcode::MakeTuple, {{4, false}, {1, false}, {3, false}}},
      {Opcode::Return, {{4, false}}}};
  module.code_objects.push_back(code);
  RuntimeDispatchRegistry dispatch;
  dispatch.register_native_handler(RuntimeNativeTypeKind::Math,
                                    lookup_const_probe_handler);
  context.dispatch_registry = &dispatch;
  lookup_const_probe_mutation = std::move(mutation);
  auto result = execute_runtime_vm(
      module, std::move(context), 1, {Value::native_type(RuntimeNativeTypeKind::Math)},
      Value::null(), Value::null());
  lookup_const_probe_mutation = {};
  return result;
}

void test_lookup_const_keeps_live_binding_and_captures() {
  using namespace sputnik::runtime;
  auto state = std::make_shared<RuntimeState>();
  auto first = make_intrusive<ClosureValue>();
  first->code_id = 17;
  first->captures = {Value::integer(7)};
  auto next = make_intrusive<ClosureValue>();
  next->code_id = 17;
  next->captures = {Value::integer(42)};
  state->module_bindings["probe.nested:answer"] = Value::closure(first);
  RuntimeVmExecutionContext context;
  context.state = state;
  const auto result = execute_lookup_const_probe(
      {"probe", "nested", "answer"}, context, [&] {
        // Rehash does not invalidate cached storage addresses. A replacement
        // Value at that address must be read without taking a closure snapshot.
        for (int i = 0; i < 2000; ++i) {
          state->module_bindings["other:" + std::to_string(i)] = Value::integer(i);
        }
        state->module_bindings["probe.nested:answer"] = Value::closure(next);
      });
  expect(result.ok() && result.value.is_tuple(), "live binding lookup executes");
  const auto &values = result.value.as_tuple()->items;
  expect(values.size() == 3 && values[0].as_closure() == first &&
             values[1].as_closure() == next && values[2].as_closure() == next &&
             values[2].as_closure()->captures[0].as_integer() == 42,
         "warmed qualified lookup reads replacements with their real captures");

  auto cell = std::make_shared<RuntimeWatchCell>(Value::integer(7));
  state->module_bindings["probe.nested:answer"] = Value::watch_cell(cell);
  const auto watched = execute_lookup_const_probe(
      {"probe", "nested", "answer"}, context,
      [&] { cell->write(Value::integer(42)); });
  expect(watched.ok() && watched.value.as_tuple()->items[0].as_integer() == 7 &&
             watched.value.as_tuple()->items[1].as_integer() == 42 &&
             watched.value.as_tuple()->items[2].as_integer() == 42,
         "warmed lookup unwraps the current watched value");

  const auto cleared = execute_lookup_const_probe(
      {"probe", "nested", "answer"}, context, [&] {
        state->module_bindings.clear();
        ++state->module_bindings_revision;
        state->module_bindings["probe.nested:answer"] = Value::integer(99);
      });
  expect(cleared.ok() && cleared.value.as_tuple()->items[1].as_integer() == 99 &&
             cleared.value.as_tuple()->items[2].as_integer() == 99,
         "binding generation change discards addresses into the cleared map");

  const auto removed = execute_lookup_const_probe(
      {"probe", "nested", "answer"}, context, [&] {
        state->module_bindings.clear();
        ++state->module_bindings_revision;
      });
  expect(!removed.ok() && removed.fault &&
             removed.fault->message == "class path ref target is unknown",
         "removed binding faults instead of returning a dangling cached value");
}

void test_lookup_const_registry_mutation_and_precedence() {
  using namespace sputnik::runtime;
  RuntimeErrorRegistry errors;
  RuntimeModuleRegistry modules;
  auto state = std::make_shared<RuntimeState>();
  state->module_bindings["Probe:Value"] = Value::integer(7);
  RuntimeVmExecutionContext context;
  context.state = state;
  context.error_registry = &errors;
  context.module_registry = &modules;

  const auto namespaced = execute_lookup_const_probe(
      {"Probe", "Value"}, context,
      [&] { errors.register_error("Probe.Value.Failure", "Exception"); });
  expect(namespaced.ok(), "new namespace lookup executes");
  const auto &namespace_values = namespaced.value.as_tuple()->items;
  expect(namespace_values[0].is_integer() &&
             namespace_values[1].is_native_error_namespace() &&
             namespace_values[1].as_native_error_namespace()->path == "Probe.Value" &&
             namespace_values[2].is_native_error_namespace() &&
             namespace_values[1].as_native_error_namespace() !=
                 namespace_values[2].as_native_error_namespace(),
         "new error namespaces supersede bindings and keep fresh-object semantics");

  modules.register_native_type_path("Probe.Value", RuntimeNativeTypeKind::Math);
  const auto exact_error = execute_lookup_const_probe(
      {"Probe", "Value"}, context,
      [&] { errors.register_error("Probe.Value", "Exception"); });
  const auto id = errors.error_id("Probe.Value");
  expect(exact_error.ok() && id &&
             exact_error.value.as_tuple()->items[0].is_native_type() &&
             exact_error.value.as_tuple()->items[1].is_native_error_class() &&
             exact_error.value.as_tuple()->items[2].as_native_error_class().error_id == *id,
         "exact builtin outranks namespaces, newly registered exact error outranks builtin");

  modules.register_native_type_path("Mutable", RuntimeNativeTypeKind::Math);
  const auto replaced = execute_lookup_const_probe(
      {"Mutable"}, context, [&] {
        modules.register_native_function_path("Mutable", RuntimeNativeFunctionKind::P);
      });
  expect(replaced.ok() && replaced.value.as_tuple()->items[0].is_native_type() &&
             replaced.value.as_tuple()->items[1].is_native_function() &&
             replaced.value.as_tuple()->items[2].as_native_function().kind ==
                 RuntimeNativeFunctionKind::P,
         "replacement builtin path invalidates warmed lookup category");

  RuntimeModuleRegistry replacement_modules;
  replacement_modules.register_task_module_path("UnusedOne");
  replacement_modules.register_task_module_path("UnusedTwo");
  replacement_modules.register_native_type_path("Mutable", RuntimeNativeTypeKind::Json);
  expect(replacement_modules.revision() == modules.revision(),
         "image swap probe uses equal-revision registries");
  const auto image_swap = execute_lookup_const_probe(
      {"Mutable"}, context, [&] {
        modules = replacement_modules;
        ++state->world_epoch;
      });
  expect(image_swap.ok() && image_swap.value.as_tuple()->items[0].is_native_function() &&
             image_swap.value.as_tuple()->items[2].as_native_type().kind ==
                 RuntimeNativeTypeKind::Json,
         "world generation also guards replacement registry contents");

  modules.register_native_type_path("LocalClass", RuntimeNativeTypeKind::Math);
  errors.register_error("LocalClass", "Exception");
  auto class_context = context;
  class_context.state = std::make_shared<RuntimeState>();
  const auto klass = execute_lookup_const_probe(
      {"LocalClass"}, class_context, [] {}, true);
  expect(klass.ok() && klass.value.as_tuple()->items[0].is_class_object() &&
             klass.value.as_tuple()->items[2].as_class_object().class_index == 0,
         "Sputnik class keeps precedence over native errors and bindings");

  modules.register_flow_module_path("FlowProbe");
  const auto flow = execute_lookup_const_probe({"FlowProbe"}, context, [] {});
  expect(flow.ok() && flow.value.as_tuple()->items[0].is_flow_module() &&
             flow.value.as_tuple()->items[0].as_flow_module() !=
                 flow.value.as_tuple()->items[1].as_flow_module() &&
             flow.value.as_tuple()->items[1].as_flow_module() !=
                 flow.value.as_tuple()->items[2].as_flow_module(),
         "warmed flow lookup keeps fresh module instances");
  modules.register_task_module_path("TaskProbe");
  const auto task = execute_lookup_const_probe({"TaskProbe"}, context, [] {});
  expect(task.ok() && task.value.as_tuple()->items[0].is_task_module() &&
             task.value.as_tuple()->items[0].as_task_module() ==
                 task.value.as_tuple()->items[2].as_task_module(),
         "task lookup keeps the VM's owning task module");
}

void test_lookup_const_quick_path_preserves_faults() {
  using namespace sputnik::bytecode;
  const auto check = [](BcModule module, const std::string &message,
                        std::int64_t ref = 0) {
    BcCode code;
    code.code_id = 1;
    code.kind = CodeKind::Method;
    code.reg_count = 1;
    code.instructions = {
        {Opcode::LookupConst, {{0, false}, {ref, ref < 0}}},
        {Opcode::Return, {{0, false}}}};
    module.code_objects = {code};
    const auto result = sputnik::runtime::execute_code(module, 1);
    expect(!result.ok() && result.fault && result.fault->message == message,
           "LOOKUP_CONST preserves fault: " + message);
  };
  check({}, "constant ref out of range");
  BcModule module;
  module.symbols = {"Unknown"};
  Constant constant;
  constant.kind = ConstantKind::Integer;
  module.const_pool = {constant};
  check(module, "LOOKUP_CONST expects path constant in current runtime");
  constant.kind = ConstantKind::Path;
  module.const_pool = {constant};
  check(module, "path constant is empty");
  constant.items = {1};
  module.const_pool = {constant};
  check(module, "path symbol ref is out of range");
  constant.items = {0};
  module.const_pool = {constant};
  check(module, "class path ref target is unknown");
  check(module, "negative operand in unsigned slot", -1);
  module.symbols.push_back("First.Unknown");
  module.symbols.push_back("Second.Unknown");
  BcClass first;
  first.class_name_sym_id = 1;
  BcClass second;
  second.class_name_sym_id = 2;
  module.classes = {first, second};
  check(module, "class path ref is ambiguous");
}

void test_manual_multi_segment_superclass_dispatch() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"physics", "Base", "Child", "answer"};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant base_path;
  base_path.kind = ConstantKind::Path;
  base_path.items = {0, 1};
  module.const_pool.push_back(base_path);

  Constant answer_value;
  answer_value.kind = ConstantKind::Integer;
  answer_value.int_value = 41;
  module.const_pool.push_back(answer_value);

  BcClass base;
  base.class_name_sym_id = 1;
  base.method_range_start = 0;
  base.method_range_count = 1;
  module.classes.push_back(base);

  BcClass child;
  child.class_name_sym_id = 2;
  child.has_superclass_ref = true;
  child.superclass_ref = 1;
  child.method_range_start = 1;
  child.method_range_count = 0;
  module.classes.push_back(child);

  BcMethod method;
  method.selector_sym_id = 3;
  method.owner_dispatch_ref = 0;
  method.signature_blob_id = 0;
  method.entry_code_id = 2;
  method.flags = 1;
  module.methods.push_back(method);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back({Opcode::Send,
                                 {{1, false},
                                  {0, false},
                                  {3, false},
                                  {0, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.instructions.push_back({Opcode::LoadK, {{0, false}, {2, false}}});
  body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 1;

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(exec.ok(), "multi-segment superclass dispatch failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 41,
         "multi-segment superclass ref should resolve through dispatch");
}

void test_manual_send_cache_receiver_class_guard() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"A", "B", "value", "+", "=="};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant zero;
  zero.kind = ConstantKind::Integer;
  zero.int_value = 0;
  module.const_pool.push_back(zero);

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  Constant two;
  two.kind = ConstantKind::Integer;
  two.int_value = 2;
  module.const_pool.push_back(two);

  BcClass class_a;
  class_a.class_name_sym_id = 0;
  class_a.method_range_start = 0;
  class_a.method_range_count = 1;
  module.classes.push_back(class_a);

  BcClass class_b;
  class_b.class_name_sym_id = 1;
  class_b.method_range_start = 1;
  class_b.method_range_count = 1;
  module.classes.push_back(class_b);

  BcMethod method_a;
  method_a.selector_sym_id = 2;
  method_a.owner_dispatch_ref = 0;
  method_a.signature_blob_id = 0;
  method_a.entry_code_id = 2;
  method_a.flags = 1;
  module.methods.push_back(method_a);

  BcMethod method_b;
  method_b.selector_sym_id = 2;
  method_b.owner_dispatch_ref = 1;
  method_b.signature_blob_id = 0;
  method_b.entry_code_id = 3;
  method_b.flags = 1;
  module.methods.push_back(method_b);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 6;
  caller.instructions.push_back({Opcode::LoadK, {{3, false}, {1, false}}});
  caller.instructions.push_back({Opcode::LoadK, {{4, false}, {2, false}}});
  caller.instructions.push_back({Opcode::Send,
                                 {{2, false},
                                  {0, false},
                                  {2, false},
                                  {0, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Send,
                                 {{3, false},
                                  {3, false},
                                  {3, false},
                                  {1, false},
                                  {4, false},
                                  {0, false},
                                  {-1, true},
                                  {1, false}}});
  caller.instructions.push_back({Opcode::Send,
                                 {{5, false},
                                  {3, false},
                                  {4, false},
                                  {1, false},
                                  {4, false},
                                  {0, false},
                                  {-1, true},
                                  {2, false}}});
  caller.instructions.push_back(
      {Opcode::JumpIfFalse, {{5, false}, {8, false}}});
  caller.instructions.push_back({Opcode::Move, {{0, false}, {1, false}}});
  caller.instructions.push_back({Opcode::Jump, {{2, false}}});
  caller.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode body_a;
  body_a.code_id = 2;
  body_a.kind = CodeKind::Method;
  body_a.reg_count = 1;
  body_a.instructions.push_back({Opcode::LoadK, {{0, false}, {2, false}}});
  body_a.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode body_b;
  body_b.code_id = 3;
  body_b.kind = CodeKind::Method;
  body_b.reg_count = 1;
  body_b.instructions.push_back({Opcode::LoadK, {{0, false}, {3, false}}});
  body_b.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body_a, body_b};

  auto a = sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  a->class_index = 0;
  auto b = sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  b->class_index = 1;

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1,
      {sputnik::runtime::Value::instance(a), sputnik::runtime::Value::instance(b)});
  expect(exec.ok(), "send cache receiver-class guard execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 2,
         "send cache should miss when receiver class changes");
}

void test_runtime_polymorphic_call_cache_and_invalidation() {
  using namespace sputnik::bytecode;
  BcModule module;
  const std::uint32_t selector = ensure_symbol_id(&module, "value");
  append_path_const(&module, {});
  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back(send_instr(1, 0, selector, {}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects.push_back(caller);
  std::vector<sputnik::runtime::Value> instances;
  // More than the cache bound also exercises eviction without stale dispatch.
  for (std::uint32_t i = 0; i < 10; ++i) {
    BcClass klass;
    klass.class_name_sym_id = ensure_symbol_id(&module, "Layer" + std::to_string(i));
    klass.method_range_start = i;
    klass.method_range_count = 1;
    module.classes.push_back(klass);
    BcMethod method;
    method.selector_sym_id = selector;
    method.owner_dispatch_ref = i;
    method.entry_code_id = i + 2;
    method.flags = 1;
    module.methods.push_back(method);
    BcCode body;
    body.code_id = i + 2;
    body.kind = CodeKind::Method;
    body.reg_count = 1;
    const auto constant = append_integer_const(&module, i);
    body.instructions.push_back({Opcode::LoadK, {{0, false}, {constant, false}}});
    body.instructions.push_back({Opcode::Return, {{0, false}}});
    module.code_objects.push_back(body);
    auto instance = sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
    instance->class_index = i;
    instance->header.class_index = i;
    instances.push_back(sputnik::runtime::Value::instance(instance));
  }
  sputnik::runtime::RuntimeWorld world(module);
  const auto invoke = [&](std::uint32_t i, std::int64_t expected) {
    const auto result = world.execute(1, {instances[i]});
    expect(result.ok() && result.value.is_integer() &&
               result.value.as_integer() == expected,
           "polymorphic cache must select the receiver's current method");
  };
  for (int repeat = 0; repeat < 10; ++repeat) {
    for (std::uint32_t i = 0; i < 6; ++i) invoke(i, i);
  }
  auto stats = world.dispatch_cache_stats();
  expect(stats.call_cache_entries == 1 && stats.call_cache_misses == 6 &&
             stats.call_cache_updates == 6 && stats.call_cache_hits == 54,
         "six receiver classes should warm once at one bytecode site");
  BcMethod replacement = module.methods[0];
  replacement.entry_code_id = module.methods[9].entry_code_id;
  expect(world.define_instance_method(0, replacement).ok(),
         "polymorphic cache method replacement should succeed");
  for (int repeat = 0; repeat < 2; ++repeat) {
    for (std::uint32_t i = 0; i < 6; ++i) invoke(i, i == 0 ? 9 : i);
  }
  stats = world.dispatch_cache_stats();
  expect(stats.call_cache_misses == 12 && stats.call_cache_hits == 60,
         "world mutation should invalidate every alternative before rewarming");
  for (int repeat = 0; repeat < 3; ++repeat) {
    for (std::uint32_t i = 0; i < 10; ++i) invoke(i, i == 0 ? 9 : i);
  }
  stats = world.dispatch_cache_stats();
  expect(stats.call_cache_misses == 20 && stats.call_cache_hits == 82 &&
             stats.call_cache_updates == 14,
         "overflow shapes must preserve hits for admitted classes without churning the cache");
  invoke(0, 9);
  invoke(9, 9);
  invoke(9, 9);
  invoke(9, 9);
  stats = world.dispatch_cache_stats();
  expect(stats.call_cache_misses == 22 && stats.call_cache_hits == 84 &&
             stats.call_cache_updates == 15,
         "a full cache must still adapt when an overflow shape becomes the hot receiver");
}

void test_constructor_call_cache_and_invalidation() {
  using namespace sputnik::bytecode;
  BcModule module;
  const auto init_symbol = ensure_symbol_id(&module, "init");
  const auto tag_symbol = ensure_symbol_id(&module, "tag");
  append_path_const(&module, {});
  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back({Opcode::Call,
      {{1, false}, {0, false}, {0, false}, {0, false}, {-1, true}, {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects.push_back(caller);
  for (std::uint32_t i = 0; i < 3; ++i) {
    if (i < 2) {
      BcClass klass;
      klass.class_name_sym_id = ensure_symbol_id(&module, "Box" + std::to_string(i));
      klass.method_range_start = i;
      klass.method_range_count = 1;
      module.classes.push_back(klass);
      BcMethod method;
      method.selector_sym_id = init_symbol;
      method.owner_dispatch_ref = i;
      method.entry_code_id = i + 2;
      method.flags = kMethodFlagInstance;
      module.methods.push_back(method);
    }
    BcCode body;
    body.code_id = i + 2;
    body.kind = CodeKind::Method;
    body.reg_count = 2;
    const auto constant = append_integer_const(&module, (i + 1) * 11);
    body.instructions.push_back({Opcode::LoadSelf, {{0, false}}});
    body.instructions.push_back({Opcode::LoadK, {{1, false}, {constant, false}}});
    body.instructions.push_back({Opcode::StoreIvar,
                                  {{0, false}, {tag_symbol, false}, {1, false}, {0, false}}});
    body.instructions.push_back({Opcode::Return, {{1, false}}});
    module.code_objects.push_back(body);
  }
  sputnik::runtime::RuntimeWorld world(module);
  const auto construct = [&](std::uint32_t index, std::int64_t tag) {
    const auto result = world.execute(1, {sputnik::runtime::Value::class_object(index)});
    expect(result.ok() && result.value.is_instance_object(),
           "cached constructor must return a fresh instance");
    const auto instance = result.value.as_instance_object();
    expect(instance->class_index == index && instance->ivars.at("tag").as_integer() == tag,
           "constructor cache must select the receiver's current init");
    return instance;
  };
  const auto first = construct(0, 11);
  for (int repeat = 0; repeat < 4; ++repeat) {
    construct(1, 22);
    expect(construct(0, 11) != first, "constructor cache must not reuse instances");
  }
  auto stats = world.dispatch_cache_stats();
  expect(stats.call_cache_misses == 2 && stats.call_cache_hits == 7,
         "constructor classes should resolve once at a shared CALL site");
  auto replacement = module.methods[0];
  replacement.entry_code_id = 4;
  expect(world.define_instance_method(0, replacement).ok(), "constructor replacement failed");
  construct(0, 33);
  construct(0, 33);
  stats = world.dispatch_cache_stats();
  expect(stats.call_cache_misses == 3 && stats.call_cache_hits == 8,
         "constructor replacement must invalidate the cache");
}

void test_value_inline_operations_preserve_ownership() {
  using namespace sputnik::runtime;
  auto instance = make_intrusive<InstanceValue>();
  const auto initial = instance->header.ref_count.load();
  {
    Value owner = Value::instance(instance);
    const auto owned = instance->header.ref_count.load();
    expect(owned == initial + 1, "Value instance factory retains ownership");
    Value copy = owner;
    expect(instance->header.ref_count.load() == owned + 1,
           "Value copy retains exactly one heap reference");
    Value moved = std::move(copy);
    expect(copy.heap_header_if() == nullptr && moved.is_instance_object() &&
               instance->header.ref_count.load() == owned + 1,
           "Value move transfers ownership and empties the source owner");
    moved = owner;
    expect(instance->header.ref_count.load() == owned + 1,
           "Value alias assignment retains before releasing");
    Value &alias = moved;
    moved = alias;
    moved = std::move(alias);
    expect(moved.is_instance_object() &&
               instance->header.ref_count.load() == owned + 1,
           "Value self copy/move preserves ownership");
    moved.reset();
    expect(moved.is_null() && instance->header.ref_count.load() == owned,
           "Value reset releases the heap reference");
    owner = Value::integer(42);
    expect(owner.is_integer() && owner.as_integer() == 42 &&
               instance->header.ref_count.load() == initial,
           "Value assignment releases managed payload before immediate storage");
  }
  expect(instance->header.ref_count.load() == initial,
         "Value scope exit preserves external instance owner");
  auto text = std::make_shared<RuntimeHeapStringValue>();
  std::weak_ptr<RuntimeHeapStringValue> weak = text;
  {
    Value owner = Value::heap_string(text);
    text.reset();
    Value copy = owner;
    Value moved = std::move(copy);
    owner = moved;
    owner.reset();
    const bool empty_source = copy.is_null() ||
        (copy.is_heap_string() && copy.as_heap_string() == nullptr);
    expect(!weak.expired() && empty_source && moved.is_heap_string() &&
               moved.is_string() && !moved.is_list(),
           "tail copy/move/reset preserve the shared payload and predicates");
    moved.reset();
    expect(weak.expired(), "last tail reference releases its original shared owner");
  }
  expect(Value::class_object(7).as_class_object().class_index == 7 &&
             Value::boolean(true).as_bool() && Value::floating(1.5).as_float() == 1.5 &&
             Value::integer(42).integer_if() != nullptr &&
             Value::null().integer_if() == nullptr,
         "inline immediate factories and accessors preserve their values");
}

void test_constructor_hook_cache_and_invalidation() {
  const auto emitted = emit_ok(
      "class Root\n"
      "class Box < Root:\n"
      "  def init(@value)\n"
      "  attr value from @value\n"
      "mixin FirstHook:\n"
      "  def after_init!(): @value = 10\n"
      "mixin SecondHook:\n"
      "  def replacement!(): @value = 100\n"
      "  def bad_hook!(required): @value = required\n"
      "def probe(): Box(5).value\n");
  const auto &module = emitted.module;
  const auto class_index = [&](const std::string &name) {
    for (std::uint32_t index = 0; index < module.classes.size(); ++index) {
      if (module.symbols[module.classes[index].class_name_sym_id] == name) {
        return index;
      }
    }
    expect(false, "constructor hook fixture class exists: " + name);
    return 0U;
  };
  const auto *probe = method_by_name(module, "probe");
  const auto *first = method_by_name(module, "after_init!");
  const auto *replacement = method_by_name(module, "replacement!");
  const auto *bad_hook = method_by_name(module, "bad_hook!");
  expect(probe && first && replacement && bad_hook,
         "constructor hook fixture methods exist");
  sputnik::runtime::RuntimeWorld world(module);
  const auto check = [&](std::int64_t expected) {
    for (int repeat = 0; repeat < 3; ++repeat) {
      const auto result = world.execute(probe->entry_code_id);
      expect(result.ok() && result.value.is_integer() &&
                 result.value.as_integer() == expected,
             "cached hook preserves fresh initialization and dispatch");
    }
  };
  check(5); // Warm the negative cache.
  expect(world.define_instance_method(class_index("Root"), *first).ok(),
         "install inherited hook after negative-cache warmup");
  check(10);
  auto second = *replacement;
  second.selector_sym_id = first->selector_sym_id;
  expect(world.define_instance_method(class_index("Root"), second).ok(),
         "replace inherited hook after positive-cache warmup");
  check(100);
  expect(world.include_mixin(class_index("Box"), class_index("FirstHook")).ok(),
         "include hook mixin after inherited-cache warmup");
  check(10);
  expect(world.define_instance_method(class_index("Box"), second).ok(),
         "own hook takes precedence after mixin-cache warmup");
  check(100);
  auto bad = *bad_hook;
  bad.selector_sym_id = first->selector_sym_id;
  expect(world.define_instance_method(class_index("Box"), bad).ok(),
         "install invalid hook shape after cache warmup");
  for (int repeat = 0; repeat < 2; ++repeat) {
    const auto result = world.execute(probe->entry_code_id);
    expect(!result.ok() && result.fault->error_name == "TypeError",
           "cached hook still validates zero-argument compatibility");
  }
  expect(world.define_instance_method(class_index("Box"), second).ok(),
         "replace invalid cached hook");
  check(100);
}

void test_cached_constructor_argument_paths_and_unwind() {
  const auto emitted = emit_ok(
      "class Eight:\n"
      "  def init(a, b, c, d, e, f, g, @last)\n"
      "  attr last from @last\n"
      "class Nine:\n"
      "  def init(a, b, c, d, e, f, g, h, @last)\n"
      "  attr last from @last\n"
      "class Defaulted:\n"
      "  def init(@last = 7)\n"
      "  attr last from @last\n"
      "class WithBlock:\n"
      "  def init(&callback): @last = callback()\n"
      "  attr last from @last\n"
      "class Failing:\n"
      "  def init(@value):\n"
      "    raise ValueError(\"init\") if value < 0\n"
      "  def after_init!():\n"
      "    raise ValueError(\"hook\") if @value == 0\n"
      "def eight(value): Eight(1, 2, 3, 4, 5, 6, 7, value).last\n"
      "def nine(value): Nine(1, 2, 3, 4, 5, 6, 7, 8, value).last\n"
      "def failing(value):\n"
      "  try:\n"
      "    Failing(value)\n"
      "    false\n"
      "  rescue ValueError:\n"
      "    true\n"
      "def probe():\n"
      "  4.times |index|:\n"
      "    raise ValueError(\"eight\") unless eight(index) == index\n"
      "    raise ValueError(\"nine\") unless nine(index) == index\n"
      "    raise ValueError(\"defaults\") unless Defaulted().last == 7\n"
      "    captured = index\n"
      "    instance = WithBlock(): captured\n"
      "    raise ValueError(\"block\") unless instance.last == index\n"
      "    raise ValueError(\"unwind\") unless failing(-1) and failing(0)\n"
      "  true\n");
  const auto *probe = method_by_name(emitted.module, "probe");
  expect(probe != nullptr, "cached constructor path probe exists");
  const auto result = sputnik::runtime::execute_code(emitted.module,
                                                   probe->entry_code_id);
  expect(result.ok(), result.fault.has_value() ? result.fault->message
                                             : "cached constructor path execution");
  expect(result.value.is_bool() && result.value.as_bool(),
         "warmed constructors preserve inline/overflow arguments, blocks, defaults and unwind");
}

void test_manual_ivar_cache_shape_guard() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"mass"};

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 3;
  code.instructions.push_back({Opcode::LoadSelf, {{1, false}}});
  code.instructions.push_back(
      {Opcode::LoadIvar, {{2, false}, {1, false}, {0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::StoreIvar, {{1, false}, {0, false}, {0, false}, {1, false}}});
  code.instructions.push_back(
      {Opcode::LoadIvar, {{2, false}, {1, false}, {0, false}, {0, false}}});
  code.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects.push_back(code);

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::integer(23)},
      sputnik::runtime::Value::instance(instance));
  expect(exec.ok(), "ivar cache shape guard execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 23,
         "ivar cache should miss after a shape-changing store");
}

void test_runtime_ivar_shape_slot_transition_stability() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"mass", "charge"};

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 4;
  code.instructions.push_back({Opcode::LoadSelf, {{2, false}}});
  code.instructions.push_back(
      {Opcode::StoreIvar, {{2, false}, {0, false}, {0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::StoreIvar, {{2, false}, {1, false}, {1, false}, {1, false}}});
  code.instructions.push_back(
      {Opcode::LoadIvar, {{3, false}, {2, false}, {0, false}, {2, false}}});
  code.instructions.push_back({Opcode::Return, {{3, false}}});
  module.code_objects.push_back(code);

  sputnik::runtime::RuntimeWorld world(module);
  auto first = sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  first->class_index = 0;
  const sputnik::runtime::ExecutionResult first_exec = world.execute(
      1,
      {sputnik::runtime::Value::integer(7), sputnik::runtime::Value::integer(11)},
      sputnik::runtime::Value::instance(first));
  expect(first_exec.ok(), "first shape transition execution failed");
  expect(first_exec.value.is_integer() && first_exec.value.as_integer() == 7,
         "shape transition test should read stored mass");
  expect(first->header.shape != nullptr && !first->header.shape->dead,
         "instance should have a live runtime shape");
  expect(first->header.shape->slot_names.size() == 2,
         "shape should allocate two ivar slots");
  expect(first->header.shape->ivar_slots.at("mass") == 0,
         "mass should occupy first slot");
  expect(first->header.shape->ivar_slots.at("charge") == 1,
         "charge should occupy second slot");
  expect(first->ivar_storage.size() == 2, "ivar storage should be slot-backed");
  expect(first->ivar_storage[0].is_integer() &&
             first->ivar_storage[0].as_integer() == 7,
         "mass slot should contain first argument");
  expect(first->ivar_storage[1].is_integer() &&
             first->ivar_storage[1].as_integer() == 11,
         "charge slot should contain second argument");
  expect(first->ivar_shape_version == first->header.shape->shape_version,
         "legacy shape version mirror should track shape descriptor");
  const std::uint64_t final_shape_id = first->header.shape->shape_id;
  const std::uint64_t final_shape_version = first->header.shape->shape_version;

  auto second = sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  second->class_index = 0;
  const sputnik::runtime::ExecutionResult second_exec = world.execute(
      1, {sputnik::runtime::Value::integer(5), sputnik::runtime::Value::integer(6)},
      sputnik::runtime::Value::instance(second));
  expect(second_exec.ok(), "second shape transition execution failed");
  expect(second->header.shape != nullptr &&
             second->header.shape->shape_id == final_shape_id,
         "same ivar growth path should reuse the same final shape");
  expect(second->header.shape->shape_version == final_shape_version,
         "reused shape should keep a stable shape version");

  const sputnik::runtime::ExecutionResult update_exec = world.execute(
      1,
      {sputnik::runtime::Value::integer(13), sputnik::runtime::Value::integer(17)},
      sputnik::runtime::Value::instance(first));
  expect(update_exec.ok(), "existing-slot store execution failed");
  expect(first->header.shape->shape_id == final_shape_id,
         "storing existing ivars should not transition shape");
  expect(first->ivar_storage[0].is_integer() &&
             first->ivar_storage[0].as_integer() == 13,
         "existing mass slot should be overwritten in place");
  expect(first->ivars.at("charge").is_integer() &&
             first->ivars.at("charge").as_integer() == 17,
         "legacy ivar map mirror should stay synchronized");
}

void test_runtime_dead_shape_rejects_ivar_access() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"mass"};

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 2;
  code.instructions.push_back({Opcode::LoadSelf, {{0, false}}});
  code.instructions.push_back(
      {Opcode::LoadIvar, {{1, false}, {0, false}, {0, false}, {0, false}}});
  code.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects.push_back(code);

  auto dead_shape = std::make_shared<sputnik::runtime::ShapeDescriptor>();
  dead_shape->dead = true;
  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->header.shape = dead_shape;
  instance->header.flags = sputnik::runtime::kObjectFlagDead;

  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {}, sputnik::runtime::Value::instance(instance));
  expect(!exec.ok(), "dead-shape ivar load should fail");
  expect(exec.fault.has_value() &&
             exec.fault->error_name == "UseAfterFreeError",
         "dead-shape ivar load should report UseAfterFreeError");
}

void test_runtime_heap_worker_arena_headers() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value list = sputnik::runtime::Value::null();
  sputnik::runtime::Value tuple = sputnik::runtime::Value::null();
  sputnik::runtime::Value map = sputnik::runtime::Value::null();
  sputnik::runtime::IntrusivePtr<sputnik::runtime::InstanceValue> instance;
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ClosureValue> closure;
  {
    sputnik::runtime::RuntimeWorkerScope worker(7);
    list = heap.make_list_value({sputnik::runtime::Value::integer(1)});
    tuple = heap.make_tuple_value({sputnik::runtime::Value::integer(2)});
    map = heap.make_symbol_map_value({{0, sputnik::runtime::Value::integer(3)}},
                                     true);
    instance = heap.make_instance_value(4);
    closure = heap.make_closure_value();
  }

  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list_ptr =
      list.as_list();
  expect(list_ptr->header.allocation_id != 0,
         "list should carry heap allocation id");
  expect(list_ptr->header.arena_worker_id == 7,
         "list should record owner arena worker");
  expect(tuple.as_tuple()->header.arena_worker_id == 7,
         "tuple should record owner arena worker");
  expect(map.as_map()->header.owner.kind ==
             sputnik::runtime::OwnerTokenKind::Shareable,
         "frozen map should remain shareable");
  expect(instance->header.kind == sputnik::runtime::HeapObjectKind::Instance &&
             instance->header.class_index == 4,
         "allocator should initialize instance header");
  expect(closure->header.kind == sputnik::runtime::HeapObjectKind::Closure,
         "allocator should initialize closure header");

  const sputnik::runtime::RuntimeHeapStats stats = heap.stats();
  const sputnik::runtime::RuntimeArenaStats *arena = arena_stats_for(stats, 7);
  expect(arena != nullptr, "worker arena stats should exist");
  expect(arena->allocations == 5 && arena->live_objects == 5,
         "worker arena should count live allocations");
  expect(stats.instance_allocations == 1 && stats.array_allocations == 2 &&
             stats.map_allocations == 1 && stats.closure_allocations == 1,
         "heap stats should split allocations by runtime object family");
}

void test_runtime_heap_remote_free_queue_drains_on_owner() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value value = sputnik::runtime::Value::null();
  {
    sputnik::runtime::RuntimeWorkerScope owner(1);
    value = heap.make_list_value({sputnik::runtime::Value::integer(9)});
  }

  {
    sputnik::runtime::RuntimeWorkerScope other_worker(2);
    value = sputnik::runtime::Value::null();
  }

  sputnik::runtime::RuntimeHeapStats queued = heap.stats();
  expect(queued.live_objects == 1, "remote free should retain object memory");
  expect(queued.remote_frees_queued == 1,
         "remote free should be queued for owner arena");
  expect(queued.remote_queue_depth == 1,
         "remote queue depth should track queued free");
  const sputnik::runtime::RuntimeArenaStats *owner_arena =
      arena_stats_for(queued, 1);
  expect(owner_arena != nullptr && owner_arena->remote_queue_depth == 1,
         "owner arena should own the remote-free queue");

  const std::uint64_t drained = heap.drain_remote_frees(1);
  expect(drained == 1, "owner drain should free one queued object");
  const sputnik::runtime::RuntimeHeapStats drained_stats = heap.stats();
  expect(drained_stats.live_objects == 0,
         "drained remote free should release memory");
  expect(drained_stats.remote_frees_drained == 1,
         "remote drain count should be recorded");
  expect(drained_stats.remote_queue_depth == 0,
         "remote queue should be empty after drain");
}

void test_runtime_heap_allocation_heavy_smoke() {
  sputnik::runtime::RuntimeHeap heap;
  {
    sputnik::runtime::RuntimeWorkerScope worker(3);
    std::vector<sputnik::runtime::Value> values;
    values.reserve(4096);
    for (std::int64_t i = 0; i < 4096; ++i) {
      values.push_back(
          heap.make_list_value({sputnik::runtime::Value::integer(i),
                                sputnik::runtime::Value::integer(i + 1)}));
    }
    const sputnik::runtime::RuntimeHeapStats live_stats = heap.stats();
    expect(live_stats.allocations == 4096 && live_stats.live_objects == 4096,
           "allocation-heavy smoke should retain all live lists");
    values.clear();
  }

  const sputnik::runtime::RuntimeHeapStats stats = heap.stats();
  expect(stats.allocations == 4096 && stats.live_objects == 0,
         "allocation-heavy smoke should free all local lists");
  expect(stats.local_frees == 4096,
         "allocation-heavy smoke should use local arena frees");
}

void test_runtime_heap_parallel_allocation_registry() {
  constexpr std::uint64_t kWorkers = 8;
  constexpr std::uint64_t kAllocationsPerWorker = 2048;
  sputnik::runtime::RuntimeHeap heap;
  std::atomic<std::uint64_t> ready{0};
  std::atomic<bool> go{false};
  std::mutex ids_mutex;
  std::vector<std::uint64_t> allocation_ids;
  allocation_ids.reserve(kWorkers * kAllocationsPerWorker);
  std::vector<std::thread> threads;

  for (std::uint64_t worker = 0; worker < kWorkers; ++worker) {
    threads.emplace_back([&, worker]() {
      sputnik::runtime::RuntimeWorkerScope scope(100 + worker);
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      std::vector<sputnik::runtime::Value> values;
      std::vector<std::uint64_t> local_ids;
      values.reserve(kAllocationsPerWorker);
      local_ids.reserve(kAllocationsPerWorker);
      for (std::uint64_t index = 0; index < kAllocationsPerWorker; ++index) {
        values.push_back(heap.make_list_value(
            {sputnik::runtime::Value::integer(
                static_cast<std::int64_t>(index))}));
        local_ids.push_back(values.back().as_list()->header.allocation_id);
      }
      {
        std::lock_guard<std::mutex> lock(ids_mutex);
        allocation_ids.insert(allocation_ids.end(), local_ids.begin(),
                              local_ids.end());
      }
      values.clear();
    });
  }

  while (ready.load(std::memory_order_acquire) != kWorkers) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (std::thread &thread : threads) {
    thread.join();
  }

  std::sort(allocation_ids.begin(), allocation_ids.end());
  const auto duplicate =
      std::adjacent_find(allocation_ids.begin(), allocation_ids.end());
  expect(duplicate == allocation_ids.end(),
         "parallel heap allocation ids should remain unique");
  const sputnik::runtime::RuntimeHeapStats stats = heap.stats();
  expect(stats.allocations == kWorkers * kAllocationsPerWorker,
         "parallel heap registry should retain every allocation record");
  expect(stats.live_objects == 0 &&
             stats.local_frees == kWorkers * kAllocationsPerWorker,
         "parallel heap registry should release every worker-local object");
  expect(stats.worker_count == kWorkers,
         "parallel heap registry should preserve independent worker arenas");
}

void test_runtime_gc_full_cycle_preserves_root_address() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value root =
      heap.make_list_value({sputnik::runtime::Value::integer(1)});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> root_ptr =
      root.as_list();
  const sputnik::runtime::ListValue *address = root_ptr.get();

  const sputnik::runtime::RuntimeGcResult result =
      heap.collect_garbage({root}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(result.marked == 1, "full GC should mark the rooted list");
  expect(result.reclaimed == 0, "full GC should not reclaim rooted list");
  expect(root.as_list().get() == address,
         "non-moving GC should preserve object address");
  expect(root_ptr->header.generation ==
             sputnik::runtime::ObjectGeneration::Mature,
         "rooted young object should promote after surviving GC");
  expect(root_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "rooted object should remain live after GC");
}

void test_runtime_gc_reclaims_unrooted_reference_cycle() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value left = heap.make_list_value({});
  sputnik::runtime::Value right = heap.make_list_value({});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> left_ptr =
      left.as_list();
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> right_ptr =
      right.as_list();
  left_ptr->items.push_back(right);
  right_ptr->items.push_back(left);

  const sputnik::runtime::RuntimeGcResult result =
      heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(result.reclaimed == 2,
         "full GC should reclaim an unrooted heap reference cycle");
  expect(left_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "left cycle node should become a GC tombstone");
  expect(right_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "right cycle node should become a GC tombstone");
  expect(left_ptr->items.empty() && right_ptr->items.empty(),
         "GC tombstone rewrite should sever outgoing references");
  expect(heap.stats().live_objects == 0,
         "GC logical reclaim should remove cycle nodes from live stats");
}

void test_runtime_gc_write_barrier_remembers_mature_to_young_edge() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value parent = heap.make_list_value({});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> parent_ptr =
      parent.as_list();

  heap.collect_garbage({parent}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(parent_ptr->header.generation ==
             sputnik::runtime::ObjectGeneration::Mature,
         "parent should be mature before remembered-set probe");

  sputnik::runtime::Value child =
      heap.make_list_value({sputnik::runtime::Value::integer(7)});
  const sputnik::runtime::RuntimeWriteBarrierResult barrier =
      heap.write_barrier(parent, child);
  expect(barrier.ok && barrier.remembered,
         "mature-to-young write should update remembered set");
  parent_ptr->items.push_back(child);
  expect(heap.stats().remembered_set_entries == 1,
         "remembered set should expose one mature-to-young edge");

  const sputnik::runtime::RuntimeGcResult young =
      heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Young);
  expect(young.reclaimed == 0,
         "young GC should retain child reachable from remembered set");
  expect(child.as_list()->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "remembered child should remain live");
}

void test_runtime_gc_write_barrier_rejects_invalid_edges() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value shared_owner = heap.make_tuple_value({});
  sputnik::runtime::Value confined_child = heap.make_list_value({});

  const sputnik::runtime::RuntimeWriteBarrierResult isolation =
      heap.write_barrier(shared_owner, confined_child);
  expect(!isolation.ok && isolation.error_name == "IsolationError",
         "shared-to-confined write should fail isolation barrier");

  sputnik::runtime::Value owner = heap.make_list_value({});
  confined_child.as_list()->header.lifetime_state =
      sputnik::runtime::ObjectLifetimeState::Deallocated;
  confined_child.as_list()->header.flags |= sputnik::runtime::kObjectFlagDead;
  const sputnik::runtime::RuntimeWriteBarrierResult lifetime =
      heap.write_barrier(owner, confined_child);
  expect(!lifetime.ok && lifetime.error_name == "UseAfterFreeError",
         "write barrier should reject deallocated heap references");

  const sputnik::runtime::RuntimeHeapStats stats = heap.stats();
  expect(stats.write_barrier_rejected_isolation == 1,
         "barrier stats should count isolation rejects");
  expect(stats.write_barrier_rejected_lifetime == 1,
         "barrier stats should count lifetime rejects");
}

void test_runtime_gc_safepoint_scans_vm_frame_roots() {
  using namespace sputnik::bytecode;

  BcModule module;
  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 2;
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::MakeList, {{1, false}, {0, false}, {1, false}}});
  code.instructions.push_back({Opcode::Safepoint, {}});
  code.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects.push_back(code);

  sputnik::runtime::RuntimeWorld world(module);
  world.request_garbage_collection(sputnik::runtime::RuntimeGcCycle::Full);
  const sputnik::runtime::ExecutionResult exec = world.execute(1);
  expect(exec.ok(), "safepoint GC probe should execute");
  expect(exec.value.is_list(), "safepoint GC probe should return list");
  expect(exec.value.as_list()->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "safepoint GC should preserve live frame register root");

  const sputnik::runtime::RuntimeHeapStats stats = world.heap_stats();
  expect(stats.gc_safepoint_collections == 1,
         "safepoint should run one requested GC cycle");
  expect(stats.gc_full_cycles == 1,
         "requested safepoint GC should be a full cycle");
}

void test_runtime_external_gc_root_provider_preserves_world_roots() {
  sputnik::bytecode::BcModule module;
  std::vector<sputnik::runtime::Value> external_roots;
  std::atomic<std::uint64_t> snapshots{0};

  sputnik::runtime::RuntimeWorldOptions options;
  options.external_gc_root_provider = [&external_roots, &snapshots]() {
    snapshots.fetch_add(1, std::memory_order_relaxed);
    return external_roots;
  };
  sputnik::runtime::RuntimeWorld world(module, std::move(options));

  sputnik::runtime::Value external_root = world.list_value({});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> external_root_ptr =
      external_root.as_list();
  external_root_ptr->items.push_back(external_root);
  external_roots.push_back(external_root);
  external_root.reset();

  const sputnik::runtime::RuntimeGcResult rooted = world.collect_garbage();
  expect(rooted.marked == 1 && rooted.reclaimed == 0,
         "external GC root provider should preserve a world-owned root");
  expect(external_root_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "provider-rooted object should remain live after explicit GC");

  external_roots.clear();
  const sputnik::runtime::RuntimeGcResult unrooted = world.collect_garbage();
  expect(unrooted.reclaimed == 1 &&
             external_root_ptr->header.lifetime_state ==
                 sputnik::runtime::ObjectLifetimeState::Deallocated,
         "clearing provider snapshot should release its external root");
  expect(snapshots.load(std::memory_order_relaxed) == 2,
         "explicit GC should take one external root snapshot per cycle");
}

void test_runtime_external_gc_root_provider_preserves_safepoint_roots() {
  using namespace sputnik::bytecode;

  BcModule module;
  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 1;
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  code.instructions.push_back({Opcode::Safepoint, {}});
  code.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects.push_back(code);

  std::vector<sputnik::runtime::Value> external_roots;
  std::atomic<std::uint64_t> snapshots{0};
  sputnik::runtime::RuntimeWorldOptions options;
  options.external_gc_root_provider = [&external_roots, &snapshots]() {
    snapshots.fetch_add(1, std::memory_order_relaxed);
    return external_roots;
  };
  sputnik::runtime::RuntimeWorld world(module, std::move(options));

  sputnik::runtime::Value external_root = world.list_value({});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> external_root_ptr =
      external_root.as_list();
  external_root_ptr->items.push_back(external_root);
  external_roots.push_back(external_root);
  external_root.reset();

  world.request_garbage_collection(sputnik::runtime::RuntimeGcCycle::Full);
  const sputnik::runtime::ExecutionResult exec = world.execute(1);
  expect(exec.ok() && exec.value.is_integer() && exec.value.as_integer() == 1,
         "external safepoint root probe should execute");
  expect(external_root_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "VM safepoint should preserve a provider-owned root");
  expect(world.heap_stats().gc_safepoint_collections == 1,
         "provider root probe should run one requested safepoint GC");
  expect(snapshots.load(std::memory_order_relaxed) == 1,
         "VM safepoint should take one external root snapshot");

  external_roots.clear();
  world.collect_garbage();
  expect(external_root_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "provider root should be released after the safepoint owner clears");
}

sputnik::bytecode::BcModule make_notebook_cell_test_module() {
  using namespace sputnik::bytecode;

  BcModule module;
  Constant forty;
  forty.kind = ConstantKind::Integer;
  forty.int_value = 40;
  module.const_pool.push_back(forty);

  BcCode cell;
  cell.code_id = 1;
  cell.kind = CodeKind::NotebookCell;
  cell.reg_count = 4;
  cell.instructions = {
      {Opcode::LoadNotebookSlot, {{0, false}, {7, false}}},
      {Opcode::LoadNotebookSlot, {{0, false}, {7, false}}},
      {Opcode::LoadK, {{1, false}, {0, false}}},
      {Opcode::IAdd, {{2, false}, {0, false}, {1, false}}},
      {Opcode::StoreNotebookSlot, {{11, false}, {2, false}}},
      {Opcode::Return, {{2, false}}},
  };
  module.code_objects.push_back(std::move(cell));
  return module;
}

void test_runtime_notebook_cell_execution_boundary() {
  using namespace sputnik::runtime;

  const sputnik::bytecode::BcModule module = make_notebook_cell_test_module();
  std::vector<std::pair<std::uint32_t, Value>> staged;
  RuntimeNotebookCellContext context;
  std::vector<std::uint32_t> observed;
  context.load_slot = [](std::uint32_t descriptor) -> std::optional<Value> {
    if (descriptor != 7U) {
      return std::nullopt;
    }
    return Value::integer(2);
  };
  context.stage_slot = [&staged](std::uint32_t descriptor, Value value) {
    staged.emplace_back(descriptor, std::move(value));
    return true;
  };
  context.observe_slot = [&observed](std::uint32_t descriptor) {
    observed.push_back(descriptor);
    return true;
  };

  RuntimeWorld world(module);
  const ExecutionResult success = world.execute_notebook_cell(1, context);
  expect(success.ok() && success.value.is_integer() &&
             success.value.as_integer() == 42,
         "notebook cell execution should load and add a slot value");
  expect(staged.size() == 1U && staged[0].first == 11U &&
             staged[0].second.is_integer() &&
             staged[0].second.as_integer() == 42,
         "notebook cell store should stage the computed value");
  expect(observed == std::vector<std::uint32_t>({7U, 7U}),
         "each successful notebook load should notify the observer once");

  RuntimeNotebookCellContext missing_input;
  missing_input.load_slot =
      [](std::uint32_t) -> std::optional<Value> { return std::nullopt; };
  missing_input.stage_slot = [](std::uint32_t, Value) { return false; };
  const ExecutionResult missing =
      world.execute_notebook_cell(1, std::move(missing_input));
  expect(!missing.ok() && missing.fault.has_value() &&
             missing.fault->error_name == "NotebookCellError",
         "missing notebook input should fault as NotebookCellError");

  RuntimeNotebookCellContext failed_stage;
  failed_stage.load_slot = [](std::uint32_t) -> std::optional<Value> {
    return Value::integer(2);
  };
  failed_stage.stage_slot = [](std::uint32_t, Value) { return false; };
  const ExecutionResult failed =
      world.execute_notebook_cell(1, std::move(failed_stage));
  expect(!failed.ok() && failed.fault.has_value() &&
             failed.fault->error_name == "NotebookCellError",
         "failed notebook staging should fault as NotebookCellError");

  RuntimeNotebookCellContext rejected_observation;
  rejected_observation.load_slot =
      [](std::uint32_t) -> std::optional<Value> { return Value::integer(2); };
  rejected_observation.stage_slot = [](std::uint32_t, Value) { return true; };
  rejected_observation.observe_slot = [](std::uint32_t) { return false; };
  const ExecutionResult rejected = world.execute_notebook_cell(
      1, std::move(rejected_observation));
  expect(!rejected.ok() && rejected.fault.has_value() &&
             rejected.fault->error_name == "NotebookCellError",
         "rejected notebook observation should fail the cell");

  const ExecutionResult ordinary = world.execute(1);
  expect(!ordinary.ok() && ordinary.fault.has_value() &&
             ordinary.fault->error_name == "NotebookCellError",
         "ordinary execute should reject notebook cell code");
}

void test_runtime_notebook_cell_store_before_later_fault_is_only_staged() {
  using namespace sputnik::bytecode;
  using namespace sputnik::runtime;

  BcModule module = make_notebook_cell_test_module();
  module.code_objects[0].instructions = {
      {Opcode::LoadK, {{0, false}, {0, false}}},
      {Opcode::StoreNotebookSlot, {{11, false}, {0, false}}},
      {Opcode::LoadNotebookSlot, {{1, false}, {99, false}}},
      {Opcode::Return, {{1, false}}},
  };

  std::vector<std::pair<std::uint32_t, Value>> staged;
  RuntimeNotebookCellContext context;
  context.load_slot =
      [](std::uint32_t) -> std::optional<Value> { return std::nullopt; };
  context.stage_slot = [&staged](std::uint32_t descriptor, Value value) {
    staged.emplace_back(descriptor, std::move(value));
    return true;
  };

  RuntimeWorld world(module);
  const ExecutionResult result = world.execute_notebook_cell(1, context);
  expect(!result.ok() && result.fault.has_value() &&
             result.fault->error_name == "NotebookCellError",
         "later notebook cell fault should be reported");
  expect(staged.size() == 1U && staged[0].first == 11U &&
             staged[0].second.is_integer() &&
             staged[0].second.as_integer() == 40,
         "store before a later fault should remain host staging only");
}

void test_runtime_notebook_cell_staged_roots_survive_safepoint() {
  using namespace sputnik::bytecode;
  using namespace sputnik::runtime;

  BcModule module;
  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  BcCode cell;
  cell.code_id = 1;
  cell.kind = CodeKind::NotebookCell;
  cell.reg_count = 3;
  cell.instructions = {
      {Opcode::LoadK, {{0, false}, {0, false}}},
      {Opcode::MakeList, {{1, false}, {0, false}, {1, false}}},
      {Opcode::StoreNotebookSlot, {{7, false}, {1, false}}},
      {Opcode::LoadNull, {{1, false}}},
      {Opcode::Safepoint, {}},
      {Opcode::LoadNotebookSlot, {{2, false}, {99, false}}},
      {Opcode::Return, {{2, false}}},
  };
  module.code_objects.push_back(std::move(cell));

  std::vector<Value> staged;
  ListValue *staged_raw = nullptr;
  RuntimeNotebookCellContext context;
  context.load_slot =
      [](std::uint32_t) -> std::optional<Value> { return std::nullopt; };
  context.stage_slot = [&staged, &staged_raw](std::uint32_t, Value value) {
    staged_raw = value.as_list().get();
    staged.push_back(std::move(value));
    return true;
  };
  context.gc_roots = [&staged]() { return staged; };

  RuntimeWorld world(module);
  world.request_garbage_collection(RuntimeGcCycle::Full);
  const ExecutionResult result = world.execute_notebook_cell(1, context);
  expect(!result.ok() && result.fault.has_value() &&
             result.fault->error_name == "NotebookCellError",
         "notebook cell should report the later missing load fault");
  expect(staged_raw != nullptr &&
             staged_raw->header.lifetime_state == ObjectLifetimeState::Live,
         "run-local staged root should survive a later VM safepoint");
}

void test_runtime_notebook_image_install_preserves_world_state() {
  using namespace sputnik::bytecode;
  using namespace sputnik::runtime;

  BcModule original = make_notebook_cell_test_module();
  original.format_version = {1, 0};
  original.language_version = {1, 0};
  original.strings = {"stable runtime name"};
  original.symbols = {"stable symbol"};
  BcCode stale = original.code_objects.front();
  stale.code_id = 2;
  original.code_objects.push_back(std::move(stale));

  BcModule replacement = make_notebook_cell_test_module();
  replacement.format_version = {1, 0};
  replacement.language_version = {1, 0};
  replacement.strings = original.strings;
  replacement.symbols = original.symbols;
  replacement.const_pool.front().int_value = 5;

  std::vector<Value> external_roots;
  RuntimeWorldOptions options;
  options.external_gc_root_provider = [&external_roots]() {
    return external_roots;
  };
  RuntimeWorld world(original, std::move(options));
  const RuntimeWatchCursor watch_cursor_before_install = world.watch_cursor();
  const RuntimeNotebookImageNameSeed initial_name_seed =
      world.notebook_image_name_seed();
  expect(initial_name_seed.strings == original.strings &&
             initial_name_seed.symbols == original.symbols,
         "notebook name seed should snapshot active runtime tables");

  Value persistent = world.list_value({});
  IntrusivePtr<ListValue> persistent_owner = persistent.as_list();
  ListValue *persistent_raw = persistent_owner.get();
  external_roots.push_back(persistent);
  persistent.reset();

  const auto context = [] {
    RuntimeNotebookCellContext context;
    context.load_slot = [](std::uint32_t descriptor) -> std::optional<Value> {
      return descriptor == 7U ? std::optional<Value>(Value::integer(2))
                              : std::nullopt;
    };
    context.stage_slot = [](std::uint32_t, Value) { return true; };
    return context;
  };

  const ExecutionResult before = world.execute_notebook_cell(1, context());
  expect(before.ok() && before.value.is_integer() &&
             before.value.as_integer() == 42,
         "notebook image install should execute the old image first");
  world.collect_garbage();
  expect(persistent_raw->header.lifetime_state == ObjectLifetimeState::Live,
         "external root should survive before notebook image install");

  const std::uint64_t epoch_before = world.world_epoch();
  const auto replacement_owner =
      std::make_shared<const BcModule>(std::move(replacement));
  const RuntimeNotebookImageInstallResult installed =
      world.install_notebook_image(replacement_owner);
  expect(installed.ok && installed.swapped,
         "valid notebook image should install atomically");
  expect(installed.previous_world_epoch == epoch_before &&
             installed.new_world_epoch == epoch_before + 1U &&
             world.world_epoch() == epoch_before + 1U,
         "notebook image install should bump world epoch once");
  expect(world.watch_cursor().source == watch_cursor_before_install.source,
         "notebook image install should preserve the world's watch stream");

  world.collect_garbage();
  expect(persistent_raw->header.lifetime_state == ObjectLifetimeState::Live,
         "notebook image install should preserve the existing heap/root provider");
  const ExecutionResult after = world.execute_notebook_cell(1, context());
  expect(after.ok() && after.value.is_integer() &&
             after.value.as_integer() == 7,
         "notebook image install should execute the replacement body");

  const ExecutionResult stale_result =
      world.execute_notebook_cell(2, context());
  expect(!stale_result.ok() && stale_result.fault.has_value() &&
             stale_result.fault->error_name == "VMError" &&
             stale_result.fault->message == "unknown code id",
         "removed notebook code ids should fail deterministically");

  BcModule appended_names = *replacement_owner;
  appended_names.strings.push_back("new runtime name");
  appended_names.symbols.push_back("new runtime symbol");
  const auto appended_owner =
      std::make_shared<const BcModule>(std::move(appended_names));
  const RuntimeNotebookImageInstallResult appended =
      world.install_notebook_image(appended_owner);
  expect(appended.ok && appended.swapped &&
             world.world_epoch() == epoch_before + 2U,
         "a compiler-seeded image may append runtime names");
  const RuntimeNotebookImageNameSeed appended_name_seed =
      world.notebook_image_name_seed();
  expect(appended_name_seed.strings == appended_owner->strings &&
             appended_name_seed.symbols == appended_owner->symbols,
         "installed notebook image should publish appended name tables");

  BcModule incompatible_names = *appended_owner;
  incompatible_names.strings.front() = "different runtime name";
  const RuntimeNotebookImageInstallResult names_rejected =
      world.install_notebook_image(
          std::make_shared<const BcModule>(std::move(incompatible_names)));
  expect(!names_rejected.ok && !names_rejected.swapped &&
             !names_rejected.diagnostics.empty() &&
             names_rejected.diagnostics.front().error_name ==
                 "NotebookImageError" &&
             world.world_epoch() == epoch_before + 2U,
         "incompatible runtime name tables should reject the image atomically");

  BcModule invalid = *replacement_owner;
  invalid.code_objects.front().kind = CodeKind::Method;
  const RuntimeNotebookImageInstallResult rejected =
      world.install_notebook_image(
          std::make_shared<const BcModule>(std::move(invalid)));
  expect(!rejected.ok && !rejected.swapped &&
             !rejected.diagnostics.empty() &&
             world.world_epoch() == epoch_before + 2U,
         "invalid notebook image should leave the active image untouched");
  expect(world.watch_cursor().source == watch_cursor_before_install.source,
         "rejected notebook image should preserve watch stream identity");
  const ExecutionResult after_rejection =
      world.execute_notebook_cell(1, context());
  expect(after_rejection.ok() && after_rejection.value.is_integer() &&
             after_rejection.value.as_integer() == 7,
         "rejected notebook image should keep the replacement body active");

  BcModule oversized = *replacement_owner;
  oversized.code_objects.front().code_id = (1U << 20) + 1U;
  const RuntimeNotebookImageInstallResult oversized_rejected =
      world.install_notebook_image(
          std::make_shared<const BcModule>(std::move(oversized)));
  expect(!oversized_rejected.ok && !oversized_rejected.swapped &&
             !oversized_rejected.diagnostics.empty() &&
             oversized_rejected.diagnostics.front().code_id == (1U << 20) + 1U &&
             world.world_epoch() == epoch_before + 2U,
         "oversized notebook code ids should reject before cache allocation");

  external_roots.clear();
  world.collect_garbage();
  expect(persistent_raw->header.lifetime_state ==
             ObjectLifetimeState::Deallocated,
         "external root should release the preserved heap object normally");
  persistent_owner.reset();
}

void test_runtime_notebook_image_install_commits_trace_atomically() {
  using namespace sputnik::bytecode;
  using namespace sputnik::runtime;

  BcModule original = make_notebook_cell_test_module();
  original.format_version = {1, 0};
  original.language_version = {1, 0};

  BcModule replacement = original;
  replacement.const_pool.front().int_value = 5;

  RuntimeWorldOptions options;
  options.record_replay_trace = true;
  RuntimeWorld world(original, std::move(options));
  const RuntimeReplayTrace before = world.replay_trace();
  const std::uint64_t epoch_before = world.world_epoch();

  const RuntimeNotebookImageInstallResult installed =
      world.install_notebook_image(
          std::make_shared<const BcModule>(std::move(replacement)));
  expect(installed.ok && installed.swapped,
         "trace-enabled notebook image should install");

  const RuntimeReplayTrace after = world.replay_trace();
  expect(after.events.size() == before.events.size() + 2U,
         "notebook install should publish exactly two trace events");
  expect(after.events[after.events.size() - 2U].name ==
                 "loader.notebook_image.load" &&
             after.events.back().name == "world.mutation",
         "notebook install trace events should be committed together");
  expect(after.events[after.events.size() - 2U].world_epoch ==
                 epoch_before + 1U &&
             after.events.back().world_epoch == epoch_before + 1U,
         "notebook install trace events should carry the committed epoch");

  BcModule invalid = make_notebook_cell_test_module();
  invalid.format_version = {1, 0};
  invalid.language_version = {1, 0};
  invalid.code_objects.front().kind = CodeKind::Method;
  const RuntimeNotebookImageInstallResult rejected =
      world.install_notebook_image(
          std::make_shared<const BcModule>(std::move(invalid)));
  const RuntimeReplayTrace after_rejection = world.replay_trace();
  expect(!rejected.ok && !rejected.swapped &&
             after_rejection.events.size() == after.events.size() &&
             world.world_epoch() == epoch_before + 1U,
         "rejected notebook image should not append a trace or epoch");
}

void test_runtime_notebook_image_install_releases_old_code_index_images() {
  using namespace sputnik::bytecode;
  using namespace sputnik::runtime;

  auto original =
      std::make_shared<const BcModule>(make_notebook_cell_test_module());
  std::weak_ptr<const BcModule> old_image = original;
  RuntimeWorld world(original, RuntimeWorldOptions{});
  original.reset();
  expect(!old_image.expired(),
         "active notebook image should be retained by RuntimeWorld");
  RuntimeNotebookCellContext context;
  context.load_slot = [](std::uint32_t descriptor) -> std::optional<Value> {
    return descriptor == 7U ? std::optional<Value>(Value::integer(2))
                            : std::nullopt;
  };
  context.stage_slot = [](std::uint32_t, Value) { return true; };
  expect(world.execute_notebook_cell(1, context).ok(),
         "retention test should populate the old image code index");

  BcModule replacement = make_notebook_cell_test_module();
  replacement.const_pool.front().int_value = 17;
  const RuntimeNotebookImageInstallResult installed =
      world.install_notebook_image(
          std::make_shared<const BcModule>(std::move(replacement)));
  expect(installed.ok && installed.swapped,
         "replacement used by retention test should install");
  expect(old_image.expired(),
         "notebook code-index cache should release the replaced image");
}

void test_runtime_gc_safepoint_preserves_caller_roots_during_call() {
  using namespace sputnik::bytecode;

  BcModule module;
  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 4;
  caller.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  caller.instructions.push_back(
      {Opcode::MakeList, {{1, false}, {0, false}, {1, false}}});
  caller.instructions.push_back(
      {Opcode::MakeClosure, {{2, false}, {2, false}, {0, false}}});
  caller.instructions.push_back({Opcode::Call,
                                 {{3, false},
                                  {2, false},
                                  {0, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode callee;
  callee.code_id = 2;
  callee.kind = CodeKind::Block;
  callee.reg_count = 1;
  callee.instructions.push_back({Opcode::Safepoint, {}});
  callee.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  callee.instructions.push_back({Opcode::Return, {{0, false}}});

  module.code_objects = {caller, callee};

  sputnik::runtime::RuntimeWorld world(module);
  world.request_garbage_collection(sputnik::runtime::RuntimeGcCycle::Full);
  const sputnik::runtime::ExecutionResult exec = world.execute(1);
  expect(exec.ok(), "call-boundary safepoint probe should execute");
  expect(exec.value.is_list(),
         "caller root should be returned after callee GC");
  expect(exec.value.as_list()->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "callee safepoint GC should preserve caller frame roots");
  const sputnik::runtime::RuntimeHeapStats stats = world.heap_stats();
  expect(stats.gc_safepoint_collections == 1,
         "callee safepoint should run requested GC once");
  expect(stats.gc_reclaimed_objects == 0,
         "callee safepoint should not reclaim caller live roots");
}

void test_runtime_gc_backedge_safepoint_preserves_live_roots() {
  using namespace sputnik::bytecode;

  BcModule module;
  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 3;
  code.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::MakeList, {{1, false}, {0, false}, {1, false}}});
  code.instructions.push_back({Opcode::LoadBool, {{2, false}, {1, false}}});
  code.instructions.push_back({Opcode::Safepoint, {}});
  code.instructions.push_back({Opcode::JumpIfFalse, {{2, false}, {7, false}}});
  code.instructions.push_back({Opcode::LoadBool, {{2, false}, {0, false}}});
  code.instructions.push_back({Opcode::Jump, {{3, false}}});
  code.instructions.push_back({Opcode::Return, {{1, false}}});
  code.safepoint_table.push_back({3, 0});
  module.code_objects.push_back(code);

  sputnik::runtime::RuntimeWorld world(module);
  world.request_garbage_collection(sputnik::runtime::RuntimeGcCycle::Full);
  const sputnik::runtime::ExecutionResult exec = world.execute(1);
  expect(exec.ok(), "backedge safepoint probe should execute");
  expect(exec.value.is_list(), "loop root should be returned after backedge");
  expect(exec.value.as_list()->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "backedge safepoint GC should preserve live loop root");
  const sputnik::runtime::RuntimeHeapStats stats = world.heap_stats();
  expect(stats.gc_safepoint_collections == 1,
         "loop safepoint should consume one GC request");
  expect(stats.gc_reclaimed_objects == 0,
         "loop safepoint should not reclaim live loop roots");
}

void test_runtime_gc_preserves_rooted_local_and_shared_cycles() {
  sputnik::runtime::RuntimeHeap heap;

  sputnik::runtime::Value local_left = heap.make_list_value({});
  sputnik::runtime::Value local_right = heap.make_list_value({});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> local_left_ptr =
      local_left.as_list();
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> local_right_ptr =
      local_right.as_list();
  local_left_ptr->items.push_back(local_right);
  local_right_ptr->items.push_back(local_left);

  const sputnik::runtime::RuntimeGcResult rooted_local =
      heap.collect_garbage({local_left}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(rooted_local.marked == 2 && rooted_local.reclaimed == 0,
         "full GC should preserve a rooted local reference cycle");
  expect(local_left_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "rooted local cycle left node should stay live");
  expect(local_right_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "rooted local cycle right node should stay live");

  local_left = sputnik::runtime::Value::null();
  local_right = sputnik::runtime::Value::null();
  const sputnik::runtime::RuntimeGcResult unrooted_local =
      heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(unrooted_local.reclaimed == 2,
         "full GC should reclaim local cycle after roots clear");

  sputnik::runtime::Value shared_left = heap.make_tuple_value({});
  sputnik::runtime::Value shared_right = heap.make_tuple_value({});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::TupleValue> shared_left_ptr =
      shared_left.as_tuple();
  sputnik::runtime::IntrusivePtr<sputnik::runtime::TupleValue> shared_right_ptr =
      shared_right.as_tuple();
  shared_left_ptr->items.push_back(shared_right);
  shared_right_ptr->items.push_back(shared_left);

  const sputnik::runtime::RuntimeGcResult rooted_shared = heap.collect_garbage(
      {shared_left}, sputnik::runtime::RuntimeGcCycle::Shared);
  expect(rooted_shared.marked == 2 && rooted_shared.reclaimed == 0,
         "shared GC should preserve a rooted shared reference cycle");
  expect(shared_left_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "rooted shared cycle left node should stay live");
  expect(shared_right_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "rooted shared cycle right node should stay live");

  shared_left = sputnik::runtime::Value::null();
  shared_right = sputnik::runtime::Value::null();
  const sputnik::runtime::RuntimeGcResult unrooted_shared =
      heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Shared);
  expect(unrooted_shared.reclaimed == 2,
         "shared GC should reclaim shared cycle after roots clear");
  expect(shared_left_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "unrooted shared cycle left node should be tombstoned");
  expect(shared_right_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "unrooted shared cycle right node should be tombstoned");
}

void test_runtime_gc_parallel_smoke() {
  sputnik::runtime::RuntimeHeap heap;
  std::vector<sputnik::runtime::Value> shared_roots;
  std::mutex roots_mutex;
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::vector<std::thread> threads;

  for (std::uint64_t worker = 0; worker < 4; ++worker) {
    threads.emplace_back(
        [&heap, &shared_roots, &roots_mutex, &ready, &go, worker]() {
          sputnik::runtime::RuntimeWorkerScope scope(30 + worker);
          std::vector<sputnik::runtime::Value> local_roots;
          for (std::int64_t i = 0; i < 64; ++i) {
            local_roots.push_back(
                heap.make_list_value({sputnik::runtime::Value::integer(i)}));
          }
          {
            std::lock_guard<std::mutex> lock(roots_mutex);
            shared_roots.insert(shared_roots.end(), local_roots.begin(),
                                local_roots.end());
          }
          ++ready;
          while (!go.load()) {
            std::this_thread::yield();
          }
          std::vector<sputnik::runtime::Value> snapshot;
          {
            std::lock_guard<std::mutex> lock(roots_mutex);
            snapshot = shared_roots;
          }
          heap.collect_garbage(snapshot, sputnik::runtime::RuntimeGcCycle::Full);
        });
  }

  while (ready.load() != 4) {
    std::this_thread::yield();
  }
  go = true;
  for (std::thread &thread : threads) {
    thread.join();
  }

  const sputnik::runtime::RuntimeHeapStats after_threads = heap.stats();
  expect(after_threads.gc_full_cycles >= 4,
         "parallel GC smoke should run full cycles from worker threads");
  expect(after_threads.live_objects == 256,
         "shared roots should keep all worker allocations live");

  shared_roots.clear();
  heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(heap.stats().live_objects == 0,
         "final full GC should reclaim worker allocations after roots clear");
}

void test_runtime_pin_roots_gc_and_rejects_stale_unpin() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value value =
      heap.make_list_value({sputnik::runtime::Value::integer(1)});
  sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list =
      value.as_list();

  sputnik::runtime::RuntimePinResult pin = heap.pin(value);
  expect(pin.ok && pin.token.active, "pin should create active token");
  expect(heap.pin_count(value) == 1, "pin count should include active token");
  expect((list->header.flags & sputnik::runtime::kObjectFlagPinned) != 0U,
         "pin should set object pinned flag");

  value = sputnik::runtime::Value::null();
  const sputnik::runtime::RuntimeGcResult pinned_gc =
      heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(pinned_gc.reclaimed == 0, "active pin should root object for GC");
  expect(list->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "pinned object should remain live after GC");

  sputnik::runtime::RuntimeUnpinResult first = heap.unpin(&pin.token);
  expect(first.ok && first.unpinned && !pin.token.active,
         "first unpin should deactivate token");
  sputnik::runtime::RuntimeUnpinResult second = heap.unpin(&pin.token);
  expect(second.ok && !second.unpinned && second.stale,
         "stale/double unpin should be guarded and return false");

  const sputnik::runtime::RuntimeGcResult after_unpin =
      heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(after_unpin.reclaimed == 1,
         "unpinned object should be collectable without roots");
  expect(list->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "GC should tombstone object after pin release");
}

void test_runtime_pin_scope_nesting_counts_and_releases() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value value = heap.make_list_value({});
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list =
      value.as_list();

  {
    sputnik::runtime::RuntimePinScope outer(heap, value);
    expect(outer.active(), "outer pin scope should be active");
    expect(heap.pin_count(value) == 1, "outer scope should pin once");
    {
      sputnik::runtime::RuntimePinScope inner(heap, value);
      expect(inner.active(), "inner pin scope should be active");
      expect(heap.pin_count(value) == 2,
             "nested scope should increment pin count");
      const sputnik::runtime::RuntimeGcResult gc =
          heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Full);
      expect(gc.reclaimed == 0, "nested active pins should prevent GC reclaim");
    }
    expect(heap.pin_count(value) == 1,
           "inner scope destructor should release one pin");
  }

  expect(heap.pin_count(value) == 0, "outer scope should release final pin");
  expect((list->header.flags & sputnik::runtime::kObjectFlagPinned) == 0U,
         "final unpin should clear object pinned flag");
}

void test_runtime_pin_scope_releases_during_exception_unwind() {
  sputnik::runtime::RuntimeHeap heap;
  const sputnik::runtime::Value value = heap.make_list_value({});
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list =
      value.as_list();

  bool caught = false;
  try {
    sputnik::runtime::RuntimePinScope scope(heap, value);
    expect(scope.active(), "exception unwind pin scope should be active");
    expect(heap.pin_count(value) == 1,
           "exception unwind pin scope should pin once");
    throw std::runtime_error("unwind pin scope");
  } catch (const std::runtime_error &) {
    caught = true;
  }

  expect(caught, "exception unwind probe should catch thrown exception");
  expect(heap.pin_count(value) == 0,
         "pin scope destructor should release during exception unwind");
  expect((list->header.flags & sputnik::runtime::kObjectFlagPinned) == 0U,
         "exception unwind should clear object pinned flag");
  const sputnik::runtime::RuntimeGcResult after_unwind =
      heap.collect_garbage({}, sputnik::runtime::RuntimeGcCycle::Full);
  expect(after_unwind.reclaimed == 1,
         "object should be collectable after exception-unwind pin release");
}

void test_runtime_pin_opaque_handle_boundary() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::IntrusivePtr<sputnik::runtime::InstanceValue> instance =
      heap.make_instance_value(2);
  sputnik::runtime::Value value = sputnik::runtime::Value::instance(instance);

  sputnik::runtime::RuntimePinResult pin = heap.pin(value);
  expect(pin.ok, "opaque pin should succeed for ordinary object");
  sputnik::runtime::RuntimeOpaqueHandleResult handle_result =
      heap.opaque_handle_for(pin.token);
  expect(handle_result.ok && handle_result.handle.active &&
             handle_result.handle.handle_id != 0,
         "opaque handle should be active and identifier based");
  expect(handle_result.handle.allocation_id == instance->header.allocation_id,
         "opaque handle should refer to allocation id, not raw layout");

  sputnik::runtime::RuntimeOpaqueHandleResult resolved =
      heap.resolve_opaque_handle(handle_result.handle);
  expect(resolved.ok && resolved.value.is_instance_object() &&
             resolved.value.as_instance_object() == instance,
         "opaque handle should resolve through runtime registry");

  sputnik::runtime::RuntimeOpaqueHandle handle = handle_result.handle;
  sputnik::runtime::RuntimeOpaqueHandleResult released =
      heap.release_opaque_handle(&handle);
  expect(released.ok && released.released && !handle.active,
         "opaque handle release should deactivate handle");
  sputnik::runtime::RuntimeOpaqueHandleResult stale =
      heap.resolve_opaque_handle(handle);
  expect(!stale.ok && stale.error_name == "LifetimeError",
         "released opaque handle should not resolve");

  sputnik::runtime::RuntimeUnpinResult unpin = heap.unpin(&pin.token);
  expect(unpin.unpinned, "opaque pin should unpin cleanly");
}

void test_runtime_pin_buffer_view_mode() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value value = heap.make_list_value(
      {sputnik::runtime::Value::integer(3), sputnik::runtime::Value::integer(4)});

  sputnik::runtime::RuntimePinResult opaque = heap.pin(value);
  expect(opaque.ok, "opaque pin should succeed");
  sputnik::runtime::RuntimeValueBufferViewResult wrong_mode =
      heap.value_buffer_view(opaque.token);
  expect(!wrong_mode.ok && wrong_mode.error_name == "TypeError",
         "buffer view should reject opaque pin token");
  heap.unpin(&opaque.token);

  sputnik::runtime::RuntimePinResult buffer =
      heap.pin(value, sputnik::runtime::RuntimePinViewKind::ValueBuffer,
               sputnik::runtime::RuntimePinPermission::ReadOnly);
  expect(buffer.ok, "buffer pin should succeed for list storage");
  sputnik::runtime::RuntimeValueBufferViewResult view =
      heap.value_buffer_view(buffer.token);
  expect(view.ok && view.view.active && view.view.size == 2 &&
             view.view.data != nullptr,
         "buffer pin should expose stable value span");
  expect(view.view.data[0].is_integer() && view.view.data[0].as_integer() == 3,
         "buffer view should point at list item storage");
  heap.unpin(&buffer.token);

  sputnik::runtime::RuntimeValueBufferViewResult after_unpin =
      heap.value_buffer_view(buffer.token);
  expect(!after_unpin.ok && after_unpin.error_name == "LifetimeError",
         "buffer view should reject stale token after unpin");
}

void test_runtime_pin_dealloc_after_pin_violation() {
  using namespace sputnik::bytecode;

  BcModule module;
  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  BcCode make_list;
  make_list.code_id = 1;
  make_list.kind = CodeKind::Method;
  make_list.reg_count = 2;
  make_list.instructions.push_back({Opcode::LoadK, {{0, false}, {0, false}}});
  make_list.instructions.push_back(
      {Opcode::MakeList, {{1, false}, {0, false}, {1, false}}});
  make_list.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode dealloc;
  dealloc.code_id = 2;
  dealloc.kind = CodeKind::Method;
  dealloc.reg_count = 2;
  dealloc.instructions.push_back(
      {Opcode::ObjDealloc, {{1, false}, {0, false}}});
  dealloc.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {make_list, dealloc};

  sputnik::runtime::RuntimeWorld world(module);
  sputnik::runtime::ExecutionResult made = world.execute(1);
  expect(made.ok() && made.value.is_list(),
         "pin dealloc probe should make list");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list =
      made.value.as_list();

  sputnik::runtime::RuntimePinResult pin = world.pin(made.value);
  expect(pin.ok, "world pin should succeed");
  sputnik::runtime::ExecutionResult blocked = world.execute(2, {made.value});
  expect(!blocked.ok() && blocked.fault.has_value() &&
             blocked.fault->error_name == "PinnedObjectError",
         "OBJ_DEALLOC should reject active pin");
  expect(list->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Live,
         "failed dealloc should not change lifetime state");

  sputnik::runtime::RuntimeUnpinResult unpin = world.unpin(&pin.token);
  expect(unpin.unpinned, "world unpin should succeed");
  sputnik::runtime::ExecutionResult released = world.execute(2, {made.value});
  expect(released.ok() && released.value.is_bool() && released.value.as_bool(),
         "OBJ_DEALLOC should succeed after pin release");
  expect(list->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "dealloc after unpin should tombstone list");
  sputnik::runtime::RuntimePinResult dead_pin = world.pin(made.value);
  expect(!dead_pin.ok && dead_pin.error_name == "UseAfterFreeError",
         "pin should reject deallocated objects");
}

void test_runtime_pin_parallel_race_smoke() {
  sputnik::runtime::RuntimeHeap heap;
  std::vector<sputnik::runtime::Value> values;
  for (std::int64_t i = 0; i < 32; ++i) {
    values.push_back(heap.make_list_value({sputnik::runtime::Value::integer(i)}));
  }

  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (std::uint64_t worker = 0; worker < 4; ++worker) {
    threads.emplace_back([&heap, &values, &failures, worker]() {
      sputnik::runtime::RuntimeWorkerScope scope(80 + worker);
      for (std::size_t i = worker; i < values.size(); i += 4) {
        for (int round = 0; round < 8; ++round) {
          sputnik::runtime::RuntimePinResult pin = heap.pin(values[i]);
          if (!pin.ok) {
            ++failures;
            continue;
          }
          const sputnik::runtime::RuntimeGcResult gc = heap.collect_garbage(
              values, sputnik::runtime::RuntimeGcCycle::Full);
          if (gc.reclaimed != 0) {
            ++failures;
          }
          sputnik::runtime::RuntimeUnpinResult unpin = heap.unpin(&pin.token);
          if (!unpin.unpinned) {
            ++failures;
          }
        }
      }
    });
  }
  for (std::thread &thread : threads) {
    thread.join();
  }

  expect(failures.load() == 0, "parallel pin/unpin smoke should not fail");
  const sputnik::runtime::RuntimeHeapStats stats = heap.stats();
  expect(stats.pin_tokens_created == 256,
         "parallel smoke should create one token per pin attempt");
  expect(stats.active_pins == 0 && stats.pinned_objects == 0,
         "parallel smoke should release all pins");
}

void test_runtime_native_wait_cancel_poll_uses_active_pin() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value value = heap.make_list_value({});
  sputnik::runtime::RuntimePinResult pin = heap.pin(value);
  expect(pin.ok, "native wait needs active pin");

  sputnik::runtime::RuntimeNativeWaitResult wait =
      heap.register_native_wait(pin.token);
  expect(wait.ok && wait.handle.active,
         "native wait registration should return active handle");
  sputnik::runtime::RuntimeNativeWaitHandle handle = wait.handle;
  sputnik::runtime::RuntimeNativeWaitResult initial_poll =
      heap.poll_native_wait(handle);
  expect(initial_poll.ok && !initial_poll.cancelled,
         "native wait should start without cancellation");

  sputnik::runtime::RuntimeNativeWaitResult cancel =
      heap.cancel_native_wait(&handle);
  expect(cancel.ok && cancel.cancelled && handle.cancellation_requested,
         "native wait cancel hook should record pending cancellation");
  sputnik::runtime::RuntimeNativeWaitResult cancelled_poll =
      heap.poll_native_wait(handle);
  expect(cancelled_poll.ok && cancelled_poll.cancelled,
         "native wait poll should observe cancellation");

  sputnik::runtime::RuntimeNativeWaitResult finish =
      heap.finish_native_wait(&handle);
  expect(finish.ok && finish.finished && !handle.active,
         "native wait finish should deactivate wait handle");
  sputnik::runtime::RuntimeNativeWaitResult stale_poll =
      heap.poll_native_wait(handle);
  expect(!stale_poll.ok && stale_poll.error_name == "LifetimeError",
         "finished native wait should reject further polls");
  heap.unpin(&pin.token);
}

void test_runtime_awaitable_select_ready_timeout_and_failure() {
  sputnik::runtime::RuntimeAwaitable awaitable;

  const sputnik::runtime::RuntimeSelectResult idle =
      sputnik::runtime::runtime_select(
          {sputnik::runtime::RuntimeSelectArm::awaitable_arm(awaitable)},
          std::chrono::hours(1), true);
  expect(idle.ok && idle.else_selected,
         "select else should run for a pending awaitable");

  const sputnik::runtime::RuntimeSelectResult timed_out =
      sputnik::runtime::runtime_select(
          {sputnik::runtime::RuntimeSelectArm::awaitable_arm(awaitable)},
          std::chrono::milliseconds(5), false);
  expect(!timed_out.ok && timed_out.timed_out &&
             timed_out.error_name == "TimeoutError",
         "select should time out for a pending awaitable");

  expect(awaitable.complete(sputnik::runtime::Value::integer(44)),
         "awaitable completion should transition pending token to ready");
  const sputnik::runtime::RuntimeSelectResult selected =
      sputnik::runtime::runtime_select(
          {sputnik::runtime::RuntimeSelectArm::awaitable_arm(awaitable)},
          std::chrono::milliseconds(20), false);
  expect(selected.ok && selected.selected &&
             selected.kind == sputnik::runtime::RuntimeSelectArmKind::Await &&
             selected.awaitable_result.ready &&
             selected.awaitable_result.value.as_integer() == 44,
         "select should choose a ready awaitable arm");

  sputnik::runtime::RuntimeAwaitable failed;
  expect(failed.fail("TypeError", "synthetic awaitable failure"),
         "awaitable fail should publish terminal failure");
  const sputnik::runtime::RuntimeSelectResult failed_selected =
      sputnik::runtime::runtime_select(
          {sputnik::runtime::RuntimeSelectArm::awaitable_arm(failed)},
          std::chrono::milliseconds(20), false);
  expect(!failed_selected.ok && failed_selected.selected &&
             failed_selected.awaitable_result.failed &&
             failed_selected.error_name == "TypeError",
         "select should surface failed awaitables as selected terminal arms");

  const sputnik::runtime::RuntimeAwaitableStats stats = awaitable.stats();
  expect(stats.completions == 1 && stats.polls >= 3,
         "awaitable stats should count completion and select polls");
}

void test_runtime_awaitable_native_wait_pin_bridge_and_scheduler() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value value =
      heap.make_list_value({sputnik::runtime::Value::integer(1)});
  sputnik::runtime::RuntimePinResult pin = heap.pin(value);
  expect(pin.ok, "native-backed awaitable needs active pin");

  sputnik::runtime::RuntimeAwaitable io =
      sputnik::runtime::RuntimeAwaitable::from_native_wait(heap, pin.token);
  expect(io.state() == sputnik::runtime::RuntimeAwaitableState::Pending &&
             io.stats().native_backed,
         "native-backed awaitable should start pending with native bridge");

  sputnik::runtime::RuntimeScheduler scheduler(2);
  std::atomic<bool> waiter_started{false};
  std::atomic<std::int64_t> observed{0};
  const std::uint64_t waiter =
      scheduler.spawn_task([&io, &waiter_started, &observed]() {
        waiter_started = true;
        const sputnik::runtime::RuntimeAwaitableResult result =
            io.await(std::chrono::milliseconds(500));
        if (result.ok && result.ready && result.value.is_integer()) {
          observed = result.value.as_integer();
        }
      });
  expect(
      wait_for_condition([&waiter_started]() { return waiter_started.load(); },
                         std::chrono::milliseconds(100)),
      "awaitable waiter task should start");
  const std::uint64_t completer =
      scheduler.spawn_sleeping_task(std::chrono::milliseconds(10), [&io]() {
        expect(io.complete(sputnik::runtime::Value::integer(99)),
               "native-backed awaitable should complete once");
      });

  const sputnik::runtime::RuntimeTaskJoinResult waiter_join =
      scheduler.join_task(waiter, std::chrono::milliseconds(1000));
  const sputnik::runtime::RuntimeTaskJoinResult completer_join =
      scheduler.join_task(completer, std::chrono::milliseconds(1000));
  expect(waiter_join.ok,
         "native-backed awaitable waiter task should complete successfully");
  expect(completer_join.ok,
         "native-backed awaitable completer task should complete successfully");
  expect(observed.load() == 99,
         "native-backed awaitable should wake scheduler task with value");

  const sputnik::runtime::RuntimeAwaitableStats io_stats = io.stats();
  expect(io_stats.completions == 1 && io_stats.native_polls > 0 &&
             io_stats.native_finishes == 1,
         "native-backed completion should poll and finish native wait");
  expect(heap.unpin(&pin.token).unpinned,
         "completed native-backed awaitable should release its pin normally");

  sputnik::runtime::RuntimePinResult stale_pin = heap.pin(value);
  expect(stale_pin.ok, "stale-pin awaitable needs active pin first");
  sputnik::runtime::RuntimeAwaitable stale =
      sputnik::runtime::RuntimeAwaitable::from_native_wait(heap, stale_pin.token);
  expect(heap.unpin(&stale_pin.token).unpinned,
         "test should make native wait pin stale before await");
  const sputnik::runtime::RuntimeAwaitableResult stale_result =
      stale.await(std::chrono::milliseconds(0));
  expect(!stale_result.ok && stale_result.failed &&
             stale_result.error_name == "LifetimeError",
         "native-backed awaitable should fail when its pin becomes stale");
}

void test_runtime_awaitable_cancellation_finishes_native_wait() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::Value value = heap.make_list_value({});
  sputnik::runtime::RuntimePinResult pin = heap.pin(value);
  expect(pin.ok, "cancelled native-backed awaitable needs active pin");

  sputnik::runtime::RuntimeAwaitable awaitable =
      sputnik::runtime::RuntimeAwaitable::from_native_wait(heap, pin.token);
  sputnik::runtime::RuntimeScheduler scheduler(2);
  std::atomic<bool> entered{false};
  std::atomic<bool> saw_cancelled_result{false};

  const std::uint64_t task =
      scheduler.spawn_task([&awaitable, &entered, &saw_cancelled_result]() {
        entered = true;
        const sputnik::runtime::RuntimeAwaitableResult result =
            awaitable.await(std::chrono::hours(1));
        if (result.cancelled && result.error_name == "CancelledError") {
          saw_cancelled_result = true;
        }
        sputnik::runtime::throw_if_runtime_task_cancelled();
      });

  expect(wait_for_condition([&entered]() { return entered.load(); },
                            std::chrono::milliseconds(100)),
         "cancellable awaitable task should enter await");
  expect(scheduler.cancel_task(task),
         "scheduler should request cancellation for awaitable task");
  const sputnik::runtime::RuntimeTaskJoinResult joined =
      scheduler.join_task(task, std::chrono::milliseconds(1000));
  expect(joined.cancelled && joined.error_name == "CancelledError" &&
             saw_cancelled_result.load(),
         "awaitable task cancellation should surface and rethrow");

  const sputnik::runtime::RuntimeAwaitableStats stats = awaitable.stats();
  expect(stats.cancellations == 1 && stats.native_cancellations == 1 &&
             stats.native_finishes == 1,
         "awaitable cancellation should cancel and finish native wait");
  expect(heap.unpin(&pin.token).unpinned,
         "cancelled native-backed awaitable should leave pin releasable");
}

void test_runtime_scheduler_runs_strands_in_parallel() {
  sputnik::runtime::RuntimeScheduler scheduler(4);
  std::atomic<int> entered{0};
  std::atomic<int> active{0};
  std::atomic<int> max_active{0};
  std::atomic<bool> release{false};

  for (int index = 0; index < 8; ++index) {
    scheduler.spawn_strand([&entered, &active, &max_active, &release]() {
      expect(sputnik::runtime::current_runtime_worker_id() != 0,
             "scheduler strand should run inside a worker scope");
      expect(sputnik::runtime::current_runtime_strand_id() != 0,
             "scheduler strand should expose current strand id");

      const int now = active.fetch_add(1) + 1;
      int observed = max_active.load();
      while (now > observed &&
             !max_active.compare_exchange_weak(observed, now)) {
      }
      entered.fetch_add(1);
      while (!release.load()) {
        std::this_thread::yield();
      }
      active.fetch_sub(1);
    });
  }

  expect(wait_for_condition([&entered]() { return entered.load() >= 4; },
                            std::chrono::milliseconds(1000)),
         "worker pool should start multiple strands");
  expect(max_active.load() >= 2,
         "worker pool should execute strands in parallel");
  release = true;
  expect(scheduler.wait_until_idle(std::chrono::milliseconds(1000)),
         "scheduler should drain runnable strands");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.worker_count == 4, "scheduler should report worker count");
  expect(stats.strands_created == 8 && stats.strands_completed == 8,
         "scheduler stats should count completed strands");
  expect(stats.max_parallel_running >= 2,
         "scheduler stats should observe parallel running strands");
}

void test_runtime_scheduler_timer_queue_wakes_sleeping_strand() {
  sputnik::runtime::RuntimeScheduler scheduler(2);
  std::atomic<int> ran{0};
  const std::uint64_t strand_id = scheduler.spawn_sleeping_strand(
      std::chrono::milliseconds(25), [&ran]() { ran.fetch_add(1); });

  const std::optional<sputnik::runtime::RuntimeStrandSnapshot> sleeping =
      scheduler.strand_snapshot(strand_id);
  expect(sleeping.has_value() &&
             sleeping->state == sputnik::runtime::RuntimeStrandState::Sleeping,
         "delayed strand should begin in sleeping state");
  expect(!scheduler.wait_until_idle(std::chrono::milliseconds(5)),
         "sleeping strand should keep scheduler non-idle before timer fires");
  expect(ran.load() == 0, "sleeping strand should not run before timer wake");

  expect(scheduler.wait_until_idle(std::chrono::milliseconds(1000)),
         "timer queue should wake delayed strand");
  expect(ran.load() == 1, "timer wake should run sleeping strand once");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.timer_wakes == 1, "scheduler should count timer wake");
  expect(stats.local_queue_enqueues == 1,
         "timer wake should enter a worker-local run queue");
}

void test_runtime_scheduler_explicit_wake_coalesces_sleeping_strand() {
  sputnik::runtime::RuntimeScheduler scheduler(2);
  std::atomic<int> ran{0};
  std::atomic<std::uint64_t> observed_strand{0};
  std::atomic<bool> release{false};

  const std::uint64_t strand_id = scheduler.spawn_sleeping_strand(
      std::chrono::hours(1), [&ran, &observed_strand, &release]() {
        observed_strand = sputnik::runtime::current_runtime_strand_id();
        ran.fetch_add(1);
        while (!release.load()) {
          std::this_thread::yield();
        }
      });

  expect(scheduler.wake_strand(strand_id),
         "first explicit wake should make sleeping strand runnable");
  expect(!scheduler.wake_strand(strand_id),
         "duplicate wake should be coalesced while strand is queued/running");
  release = true;
  expect(scheduler.wait_until_idle(std::chrono::milliseconds(1000)),
         "explicit wake should drain sleeping strand without waiting timer");
  expect(ran.load() == 1, "coalesced wakes should run strand once");
  expect(observed_strand.load() == strand_id,
         "woken strand should preserve current strand id");

  const std::optional<sputnik::runtime::RuntimeStrandSnapshot> finished =
      scheduler.strand_snapshot(strand_id);
  expect(finished.has_value() &&
             finished->state == sputnik::runtime::RuntimeStrandState::Finished,
         "woken strand should finish");
  expect(finished->explicit_wakes == 1,
         "strand snapshot should count one accepted explicit wake");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.explicit_wakes == 1 && stats.coalesced_wakes == 1,
         "scheduler should count accepted and coalesced wakes");
  expect(stats.strands_completed == 1,
         "explicit wake strand should complete exactly once");
  expect(stats.timer_queue_depth == 0 && stats.sleeping_strands == 0,
         "stale timer entry should not keep a woken strand logically sleeping");
}

void test_runtime_task_join_rethrows_failure() {
  sputnik::runtime::RuntimeScheduler scheduler(2);
  const std::uint64_t task_id = scheduler.spawn_task([]() {
    throw sputnik::runtime::RuntimeTaskFailure("BoomError", "child failed");
  });

  const sputnik::runtime::RuntimeTaskJoinResult join =
      scheduler.join_task(task_id, std::chrono::milliseconds(1000));
  expect(!join.ok && join.joined &&
             join.state == sputnik::runtime::RuntimeStrandState::Failed,
         "join should observe failed task state");
  expect(join.error_name == "BoomError" && join.message == "child failed",
         "join should rethrow task failure metadata");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.tasks_created == 1 && stats.tasks_failed == 1,
         "task stats should count failed task");
}

void test_runtime_task_join_timeout_does_not_cancel_task() {
  sputnik::runtime::RuntimeScheduler scheduler(2);
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};

  const std::uint64_t task_id = scheduler.spawn_task([&entered, &release]() {
    entered = true;
    while (!release.load()) {
      std::this_thread::yield();
    }
  });

  expect(wait_for_condition([&entered]() { return entered.load(); },
                            std::chrono::milliseconds(1000)),
         "timeout probe task should start");
  const sputnik::runtime::RuntimeTaskJoinResult timed_out =
      scheduler.join_task(task_id, std::chrono::milliseconds(10));
  expect(!timed_out.ok && timed_out.timed_out &&
             timed_out.error_name == "TimeoutError",
         "timed join should return TimeoutError");

  const std::optional<sputnik::runtime::RuntimeTaskSnapshot> snapshot =
      scheduler.task_snapshot(task_id);
  expect(snapshot.has_value() && !snapshot->cancellation_requested,
         "join timeout should not request task cancellation");

  release = true;
  const sputnik::runtime::RuntimeTaskJoinResult joined =
      scheduler.join_task(task_id, std::chrono::milliseconds(1000));
  expect(joined.ok && joined.state == sputnik::runtime::RuntimeStrandState::Done,
         "task should still finish after join timeout");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.task_join_timeouts == 1 && stats.tasks_completed == 1,
         "task stats should count timeout and later completion");
}

void test_runtime_task_cancel_is_cooperative_safepoint() {
  sputnik::runtime::RuntimeScheduler scheduler(2);
  std::atomic<bool> entered{false};
  std::atomic<bool> observed_cancel{false};

  const std::uint64_t task_id =
      scheduler.spawn_task([&entered, &observed_cancel]() {
        entered = true;
        while (!sputnik::runtime::current_runtime_task_cancel_requested()) {
          std::this_thread::yield();
        }
        observed_cancel = true;
        sputnik::runtime::throw_if_runtime_task_cancelled();
      });

  expect(wait_for_condition([&entered]() { return entered.load(); },
                            std::chrono::milliseconds(1000)),
         "cancellable task should start");
  expect(scheduler.cancel_task(task_id),
         "cancel_task should request cancellation");

  const sputnik::runtime::RuntimeTaskJoinResult join =
      scheduler.join_task(task_id, std::chrono::milliseconds(1000));
  expect(!join.ok && join.cancelled && join.error_name == "CancelledError",
         "cancelled task should join with CancelledError");
  expect(observed_cancel.load(), "task should observe cancellation flag");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.task_cancellation_requests == 1 && stats.tasks_cancelled == 1,
         "task stats should count cooperative cancellation");
}

void test_vm_cancelled_mutex_child_does_not_fail_parent() {
  const auto cancelled_child = execute_emitted_init(R"(
from sync import Mutex
from sync import Channel

mutex = Mutex.new()
ready = Channel.new(capacity: 1)
parent = task.spawn:
  mutex.lock()
  child = task.spawn:
    ready.send(1)
    mutex.lock(timeout: 2.0)
    mutex.unlock()
  # The child has started and cannot acquire the parent's mutex.
  ready.recv(timeout: 2.0)
  child.cancel()
  try:
    child.wait(timeout: 2.0)
  rescue CancelledError:
    null
  mutex.unlock()
  if child.cancelled?() and not child.failed?(): 42 else: 0
parent.wait(timeout: 3.0)
)");
  expect(cancelled_child.ok(),
         "cancelling a VM child blocked on a mutex must not fail its parent");
  expect(cancelled_child.value.is_integer() &&
             cancelled_child.value.as_integer() == 42,
         "explicit cancellation must leave the child cancelled, not failed");

  const auto raised_error = execute_emitted_init(R"(
handle = task.spawn:
  raise CancelledError.new("application error")
try:
  handle.wait(timeout: 2.0)
rescue CancelledError:
  if handle.failed?() and not handle.cancelled?(): 42 else: 0
)");
  expect(raised_error.ok() && raised_error.value.is_integer() &&
             raised_error.value.as_integer() == 42,
         "user-raised CancelledError without cancellation must remain a failure");
}

void test_runtime_structured_task_scope_propagates_first_failure() {
  sputnik::runtime::RuntimeScheduler scheduler(3);
  std::atomic<bool> sibling_started{false};
  std::atomic<bool> sibling_cancelled{false};
  std::atomic<bool> allow_failure{false};

  const std::uint64_t parent_id = scheduler.spawn_task(
      [&scheduler, &sibling_started, &sibling_cancelled, &allow_failure]() {
        scheduler.spawn_task([&sibling_started, &sibling_cancelled]() {
          sibling_started = true;
          while (!sputnik::runtime::current_runtime_task_cancel_requested()) {
            std::this_thread::yield();
          }
          sibling_cancelled = true;
          sputnik::runtime::throw_if_runtime_task_cancelled();
        });
        scheduler.spawn_task([&allow_failure]() {
          while (!allow_failure.load()) {
            std::this_thread::yield();
          }
          throw sputnik::runtime::RuntimeTaskFailure("ChildBoom",
                                                   "first child failed");
        });
      });

  expect(
      wait_for_condition(
          [&scheduler, parent_id, &sibling_started]() {
            const std::optional<sputnik::runtime::RuntimeTaskSnapshot> snapshot =
                scheduler.task_snapshot(parent_id);
            return snapshot.has_value() &&
                   snapshot->state ==
                       sputnik::runtime::RuntimeStrandState::Waiting &&
                   snapshot->active_children == 2 && sibling_started.load();
          },
          std::chrono::milliseconds(1000)),
      "parent should wait for structured children at scope exit");
  expect(sibling_started.load(), "sibling should be running before failure");

  allow_failure = true;
  const sputnik::runtime::RuntimeTaskJoinResult join =
      scheduler.join_task(parent_id, std::chrono::milliseconds(1000));
  expect(!join.ok && join.joined &&
             join.state == sputnik::runtime::RuntimeStrandState::Failed,
         "parent join should fail after first child failure");
  expect(join.error_name == "ChildBoom" && join.message == "first child failed",
         "parent join should report first child failure");
  expect(sibling_cancelled.load(),
         "first child failure should cancel running sibling");

  const std::optional<sputnik::runtime::RuntimeTaskSnapshot> snapshot =
      scheduler.task_snapshot(parent_id);
  expect(snapshot.has_value() &&
             snapshot->state == sputnik::runtime::RuntimeStrandState::Failed &&
             snapshot->total_children == 2 && snapshot->active_children == 0,
         "failed parent should retain structured child snapshot");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.structured_child_tasks == 2 &&
             stats.first_failure_cancellations == 1,
         "structured stats should count child links and first-failure cancel");
  expect(stats.tasks_failed == 2 && stats.tasks_cancelled == 1,
         "structured failure should fail child and parent, and cancel sibling");
}

void test_runtime_channel_rendezvous_fifo_close() {
  sputnik::runtime::RuntimeChannel channel(0);
  sputnik::runtime::RuntimeScheduler scheduler(4);
  std::atomic<int> senders_released{0};
  std::mutex received_mutex;
  std::vector<std::int64_t> received;

  for (int index = 1; index <= 3; ++index) {
    scheduler.spawn_task([&channel, &senders_released, index]() {
      const sputnik::runtime::RuntimeChannelResult send =
          channel.send(sputnik::runtime::Value::integer(index),
                       std::chrono::milliseconds(1000));
      expect(send.ok && send.sent, "rendezvous channel send should complete");
      senders_released.fetch_add(1);
    });
    expect(wait_for_condition(
               [&channel, index]() {
                 return channel.stats().pending_senders ==
                        static_cast<std::uint64_t>(index);
               },
               std::chrono::milliseconds(1000)),
           "rendezvous sender should enter FIFO wait queue");
  }

  expect(senders_released.load() == 0,
         "rendezvous sends should not complete before recv");

  scheduler.spawn_task([&channel, &received, &received_mutex]() {
    for (int expected = 1; expected <= 3; ++expected) {
      const sputnik::runtime::RuntimeChannelResult recv =
          channel.recv(std::chrono::milliseconds(1000));
      expect(recv.ok && recv.received && recv.value.is_integer(),
             "rendezvous channel recv should return sent value");
      std::lock_guard<std::mutex> lock(received_mutex);
      received.push_back(recv.value.as_integer());
      expect(recv.value.as_integer() == expected,
             "rendezvous channel should preserve FIFO send order");
    }
    expect(channel.close(), "channel close should succeed once");
    const sputnik::runtime::RuntimeChannelResult closed =
        channel.recv(std::chrono::milliseconds(10));
    expect(!closed.ok && closed.closed &&
               closed.error_name == "ChannelClosedError",
           "closed empty channel recv should report ChannelClosedError");
  });

  expect(scheduler.wait_until_idle(std::chrono::milliseconds(1000)),
         "rendezvous channel tasks should drain");
  expect(senders_released.load() == 3,
         "all rendezvous senders should complete after receives");
  {
    std::lock_guard<std::mutex> lock(received_mutex);
    expect(received.size() == 3 && received[0] == 1 && received[1] == 2 &&
               received[2] == 3,
           "rendezvous channel should receive all values in order");
  }

  const sputnik::runtime::RuntimeChannelStats stats = channel.stats();
  expect(stats.sends == 3 && stats.receives == 3 && stats.closes == 1,
         "rendezvous channel stats should count sends, receives, and close");
}

void test_runtime_channel_buffered_close_and_shareability_gate() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::RuntimeChannel channel(2);

  const sputnik::runtime::RuntimeChannelResult first =
      channel.send(sputnik::runtime::Value::integer(10));
  const sputnik::runtime::RuntimeChannelResult second =
      channel.send(sputnik::runtime::Value::integer(11));
  expect(first.ok && second.ok, "buffered channel should accept capacity");

  const sputnik::runtime::Value confined = heap.make_list_value({});
  expect(!sputnik::runtime::runtime_value_is_shareable(confined),
         "mutable list should not be shareable");
  const sputnik::runtime::RuntimeChannelResult rejected =
      channel.send(confined, std::chrono::milliseconds(0));
  expect(!rejected.ok && rejected.error_name == "IsolationError",
         "channel send should reject confined payloads");

  const sputnik::runtime::Value transitively_confined =
      heap.make_list_value({confined}, true);
  expect(!sputnik::runtime::runtime_value_is_shareable(transitively_confined),
         "frozen collection with confined payload should not be shareable");
  const sputnik::runtime::RuntimeChannelResult nested_rejected =
      channel.send(transitively_confined, std::chrono::milliseconds(0));
  expect(!nested_rejected.ok && nested_rejected.error_name == "IsolationError",
         "channel send should reject transitively confined payloads");

  const sputnik::runtime::RuntimeChannelResult recv_first = channel.recv();
  const sputnik::runtime::RuntimeChannelResult recv_second = channel.recv();
  expect(recv_first.ok && recv_first.value.as_integer() == 10,
         "buffered channel should receive first queued value");
  expect(recv_second.ok && recv_second.value.as_integer() == 11,
         "buffered channel should receive second queued value");

  const sputnik::runtime::RuntimeChannelResult timed_out =
      channel.recv(std::chrono::milliseconds(5));
  expect(!timed_out.ok && timed_out.timed_out &&
             timed_out.error_name == "TimeoutError",
         "empty open channel recv should support timeout");

  const sputnik::runtime::RuntimeChannelResult queued_after_timeout =
      channel.send(sputnik::runtime::Value::integer(12));
  expect(queued_after_timeout.ok, "buffered channel should accept later send");
  expect(channel.close(), "buffered channel close should succeed");
  const sputnik::runtime::RuntimeChannelResult send_after_close =
      channel.send(sputnik::runtime::Value::integer(13));
  expect(!send_after_close.ok && send_after_close.closed &&
             send_after_close.error_name == "ChannelClosedError",
         "send into closed channel should fail");
  const sputnik::runtime::RuntimeChannelResult recv_buffered_after_close =
      channel.recv();
  expect(recv_buffered_after_close.ok &&
             recv_buffered_after_close.value.as_integer() == 12,
         "closed buffered channel should drain queued values first");
  const sputnik::runtime::RuntimeChannelResult closed_empty = channel.recv();
  expect(!closed_empty.ok && closed_empty.closed &&
             closed_empty.error_name == "ChannelClosedError",
         "closed empty buffered channel should fail recv");

  const sputnik::runtime::RuntimeChannelStats stats = channel.stats();
  expect(stats.sends == 3 && stats.receives == 3 &&
             stats.receive_timeouts == 1 && stats.isolation_rejections == 2,
         "buffered channel stats should count success, timeout, and isolation");
}

void test_runtime_move_slot_channel_transfer_and_moved_guard() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::RuntimeChannel plain_channel(1);

  sputnik::runtime::Value list;
  {
    sputnik::runtime::RuntimeStrandScope sender_scope(41);
    list = heap.make_list_value({sputnik::runtime::Value::integer(7)}, false);
  }

  const sputnik::runtime::RuntimeChannelResult plain_send =
      plain_channel.send(list, std::chrono::milliseconds(0));
  expect(!plain_send.ok && plain_send.error_name == "IsolationError",
         "plain channel send should reject confined mutable payload");

  sputnik::runtime::RuntimeMoveSlot slot(list);
  sputnik::runtime::RuntimeChannel moved_channel(1);
  {
    sputnik::runtime::RuntimeStrandScope sender_scope(41);
    const sputnik::runtime::RuntimeChannelResult moved_send =
        moved_channel.send(slot, std::chrono::milliseconds(10));
    expect(moved_send.ok && moved_send.sent,
           "moved channel send should accept confined payload");
  }
  expect(slot.moved(), "successful moved send should mark slot moved");

  const sputnik::runtime::RuntimeMoveResult moved_read = slot.read();
  expect(!moved_read.ok && moved_read.error_name == "MovedValueError",
         "reading moved-from slot should fail");
  expect(list.as_list()->header.owner.kind ==
             sputnik::runtime::OwnerTokenKind::Sync,
         "moved payload should be in transit before recv");

  {
    sputnik::runtime::RuntimeStrandScope receiver_scope(42);
    const sputnik::runtime::RuntimeChannelResult moved_recv =
        moved_channel.recv(std::chrono::milliseconds(10));
    expect(moved_recv.ok && moved_recv.received && moved_recv.value.is_list(),
           "moved channel recv should return payload");
    expect(moved_recv.value.as_list()->header.owner.kind ==
                   sputnik::runtime::OwnerTokenKind::Confined &&
               moved_recv.value.as_list()->header.owner.strand_id == 42,
           "recv should adopt moved payload to receiver strand");
  }

  const sputnik::runtime::Value frozen = heap.make_list_value({}, true);
  sputnik::runtime::RuntimeMoveSlot frozen_slot(frozen);
  const sputnik::runtime::RuntimeChannelResult rejected_move =
      moved_channel.send(frozen_slot, std::chrono::milliseconds(0));
  expect(!rejected_move.ok && rejected_move.error_name == "MoveError",
         "move should reject already-shareable payloads");
  expect(frozen_slot.read().ok,
         "failed move reservation should leave source slot readable");
}

void test_runtime_select_rotates_ready_arms_and_handles_else_timeout() {
  sputnik::runtime::RuntimeChannel first(1);
  sputnik::runtime::RuntimeChannel second(1);
  int first_selected = 0;
  int second_selected = 0;

  for (int iteration = 0; iteration < 8; ++iteration) {
    expect(first.send(sputnik::runtime::Value::integer(iteration)).ok,
           "first select channel should accept buffered value");
    expect(second.send(sputnik::runtime::Value::integer(100 + iteration)).ok,
           "second select channel should accept buffered value");

    const sputnik::runtime::RuntimeSelectResult selected =
        sputnik::runtime::runtime_select(
            {sputnik::runtime::RuntimeSelectArm::recv(first),
             sputnik::runtime::RuntimeSelectArm::recv(second)},
            std::chrono::milliseconds(20));
    expect(selected.ok && selected.selected &&
               selected.kind == sputnik::runtime::RuntimeSelectArmKind::Recv,
           "select should choose a ready recv arm");
    if (selected.arm_index == 0) {
      ++first_selected;
      expect(second.recv().ok, "unselected second channel should drain");
    } else {
      ++second_selected;
      expect(first.recv().ok, "unselected first channel should drain");
    }
  }
  expect(first_selected > 0 && second_selected > 0,
         "select should rotate among ready arms instead of fixed left bias");

  sputnik::runtime::RuntimeChannel empty(0);
  const sputnik::runtime::RuntimeSelectResult else_result =
      sputnik::runtime::runtime_select(
          {sputnik::runtime::RuntimeSelectArm::recv(empty)},
          std::chrono::hours(1), true);
  expect(else_result.ok && else_result.else_selected,
         "select else should run immediately when no arm is ready");

  const sputnik::runtime::RuntimeSelectResult timeout_result =
      sputnik::runtime::runtime_select(
          {sputnik::runtime::RuntimeSelectArm::recv(empty)},
          std::chrono::milliseconds(5), false);
  expect(!timeout_result.ok && timeout_result.timed_out &&
             timeout_result.error_name == "TimeoutError",
         "select without else should support bounded timeout");
}

void test_runtime_select_send_move_arm_commits_only_when_ready() {
  sputnik::runtime::RuntimeHeap heap;
  sputnik::runtime::RuntimeChannel rendezvous(0);
  sputnik::runtime::RuntimeChannel buffered(1);
  sputnik::runtime::Value packet;
  {
    sputnik::runtime::RuntimeStrandScope sender_scope(71);
    packet = heap.make_list_value({sputnik::runtime::Value::integer(71)}, false);
  }

  sputnik::runtime::RuntimeMoveSlot slot(packet);
  {
    sputnik::runtime::RuntimeStrandScope sender_scope(71);
    const sputnik::runtime::RuntimeSelectResult idle =
        sputnik::runtime::runtime_select(
            {sputnik::runtime::RuntimeSelectArm::send_moved(rendezvous, slot)},
            std::chrono::hours(1), true);
    expect(
        idle.ok && idle.else_selected,
        "select send arm should not commit move when rendezvous is not ready");
    expect(slot.read().ok,
           "unselected moved send arm should leave slot readable");

    const sputnik::runtime::RuntimeSelectResult sent =
        sputnik::runtime::runtime_select(
            {sputnik::runtime::RuntimeSelectArm::send_moved(buffered, slot)},
            std::chrono::milliseconds(20), false);
    expect(sent.ok && sent.selected && sent.channel_result.sent,
           "ready select send arm should commit moved payload");
  }
  expect(!slot.read().ok && slot.moved(),
         "selected moved send arm should mark slot moved-from");

  {
    sputnik::runtime::RuntimeStrandScope receiver_scope(72);
    const sputnik::runtime::RuntimeChannelResult recv = buffered.recv();
    expect(recv.ok && recv.value.as_list()->header.owner.strand_id == 72,
           "select moved send payload should be adopted by receiver");
  }
}

void test_runtime_supervisor_one_for_one_keeps_sibling_running() {
  sputnik::runtime::RuntimeScheduler scheduler(3);
  std::atomic<bool> sibling_started{false};
  std::atomic<bool> sibling_cancelled{false};
  std::atomic<bool> release_sibling{false};
  std::atomic<bool> allow_failure{false};

  sputnik::runtime::RuntimeTaskOptions options;
  options.policy = sputnik::runtime::RuntimeSupervisorPolicy::OneForOne;
  const std::uint64_t parent_id = scheduler.spawn_task(
      options, [&scheduler, &sibling_started, &sibling_cancelled,
                &release_sibling, &allow_failure]() {
        scheduler.spawn_task(
            [&sibling_started, &sibling_cancelled, &release_sibling]() {
              sibling_started = true;
              while (!release_sibling.load() &&
                     !sputnik::runtime::current_runtime_task_cancel_requested()) {
                std::this_thread::yield();
              }
              if (sputnik::runtime::current_runtime_task_cancel_requested()) {
                sibling_cancelled = true;
                sputnik::runtime::throw_if_runtime_task_cancelled();
              }
            });
        scheduler.spawn_task([&allow_failure]() {
          while (!allow_failure.load()) {
            std::this_thread::yield();
          }
          throw sputnik::runtime::RuntimeTaskFailure("ChildBoom",
                                                   "one-for-one child failed");
        });
      });

  expect(wait_for_condition(
             [&scheduler, parent_id, &sibling_started]() {
               const auto snapshot = scheduler.task_snapshot(parent_id);
               return snapshot.has_value() && snapshot->active_children == 2 &&
                      sibling_started.load();
             },
             std::chrono::milliseconds(1000)),
         "one-for-one parent should wait for both children");

  allow_failure = true;
  expect(wait_for_condition(
             [&scheduler, parent_id]() {
               const auto snapshot = scheduler.task_snapshot(parent_id);
               return snapshot.has_value() && snapshot->active_children == 1;
             },
             std::chrono::milliseconds(1000)),
         "one-for-one child failure should leave sibling active");
  expect(!sibling_cancelled.load(),
         "one-for-one policy should not cancel unrelated sibling");

  const sputnik::runtime::RuntimeTaskJoinResult timed =
      scheduler.join_task(parent_id, std::chrono::milliseconds(10));
  expect(!timed.ok && timed.timed_out,
         "one-for-one parent should keep waiting for live sibling");

  release_sibling = true;
  const sputnik::runtime::RuntimeTaskJoinResult joined =
      scheduler.join_task(parent_id, std::chrono::milliseconds(1000));
  expect(!joined.ok && joined.joined && joined.error_name == "ChildBoom",
         "one-for-one parent should report failed child after siblings drain");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.supervisor_one_for_one_failures == 1 &&
             stats.first_failure_cancellations == 0,
         "one-for-one stats should record non-cancelling child failure");
}

void test_runtime_supervisor_one_for_all_cancels_all_siblings() {
  sputnik::runtime::RuntimeScheduler scheduler(4);
  std::atomic<int> sibling_cancellations{0};
  std::atomic<bool> allow_failure{false};

  sputnik::runtime::RuntimeTaskOptions options;
  options.policy = sputnik::runtime::RuntimeSupervisorPolicy::OneForAll;
  const std::uint64_t parent_id = scheduler.spawn_task(
      options, [&scheduler, &sibling_cancellations, &allow_failure]() {
        for (int index = 0; index < 2; ++index) {
          scheduler.spawn_task([&sibling_cancellations]() {
            while (!sputnik::runtime::current_runtime_task_cancel_requested()) {
              std::this_thread::yield();
            }
            sibling_cancellations.fetch_add(1);
            sputnik::runtime::throw_if_runtime_task_cancelled();
          });
        }
        scheduler.spawn_task([&allow_failure]() {
          while (!allow_failure.load()) {
            std::this_thread::yield();
          }
          throw sputnik::runtime::RuntimeTaskFailure("AllBoom",
                                                   "one-for-all failed");
        });
      });

  expect(wait_for_condition(
             [&scheduler, parent_id]() {
               const auto snapshot = scheduler.task_snapshot(parent_id);
               return snapshot.has_value() && snapshot->active_children == 3;
             },
             std::chrono::milliseconds(1000)),
         "one-for-all parent should start all children");
  allow_failure = true;

  const sputnik::runtime::RuntimeTaskJoinResult joined =
      scheduler.join_task(parent_id, std::chrono::milliseconds(1000));
  expect(!joined.ok && joined.error_name == "AllBoom",
         "one-for-all parent should fail with child error");
  expect(sibling_cancellations.load() == 2,
         "one-for-all should cancel all running siblings");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.supervisor_one_for_all_cancellations == 1,
         "one-for-all stats should record policy cancellation");
}

void test_runtime_supervisor_rest_for_one_cancels_later_siblings_only() {
  sputnik::runtime::RuntimeScheduler scheduler(4);
  std::atomic<bool> earlier_started{false};
  std::atomic<bool> later_started{false};
  std::atomic<bool> earlier_cancelled{false};
  std::atomic<bool> later_cancelled{false};
  std::atomic<bool> release_earlier{false};
  std::atomic<bool> allow_failure{false};

  sputnik::runtime::RuntimeTaskOptions options;
  options.policy = sputnik::runtime::RuntimeSupervisorPolicy::RestForOne;
  const std::uint64_t parent_id = scheduler.spawn_task(
      options,
      [&scheduler, &earlier_started, &earlier_cancelled, &later_started,
       &later_cancelled, &release_earlier, &allow_failure]() {
        scheduler.spawn_task(
            [&earlier_started, &earlier_cancelled, &release_earlier]() {
              earlier_started = true;
              while (!release_earlier.load() &&
                     !sputnik::runtime::current_runtime_task_cancel_requested()) {
                std::this_thread::yield();
              }
              if (sputnik::runtime::current_runtime_task_cancel_requested()) {
                earlier_cancelled = true;
                sputnik::runtime::throw_if_runtime_task_cancelled();
              }
            });
        scheduler.spawn_task([&allow_failure]() {
          while (!allow_failure.load()) {
            std::this_thread::yield();
          }
          throw sputnik::runtime::RuntimeTaskFailure("RestBoom",
                                                   "middle child failed");
        });
        scheduler.spawn_task([&later_started, &later_cancelled]() {
          later_started = true;
          while (!sputnik::runtime::current_runtime_task_cancel_requested()) {
            std::this_thread::yield();
          }
          later_cancelled = true;
          sputnik::runtime::throw_if_runtime_task_cancelled();
        });
      });

  expect(wait_for_condition(
             [&scheduler, parent_id, &earlier_started]() {
               const auto snapshot = scheduler.task_snapshot(parent_id);
               return snapshot.has_value() && snapshot->active_children == 3 &&
                      earlier_started.load();
             },
             std::chrono::milliseconds(1000)),
         "rest-for-one parent should start ordered children");
  expect(wait_for_condition([&later_started]() { return later_started.load(); },
                            std::chrono::milliseconds(1000)),
         "rest-for-one later sibling should start before failure is released");
  allow_failure = true;
  expect(wait_for_condition(
             [&later_cancelled]() { return later_cancelled.load(); },
             std::chrono::milliseconds(1000)),
         "rest-for-one should cancel later sibling");
  expect(!earlier_cancelled.load(),
         "rest-for-one should leave earlier sibling running");

  release_earlier = true;
  const sputnik::runtime::RuntimeTaskJoinResult joined =
      scheduler.join_task(parent_id, std::chrono::milliseconds(1000));
  expect(!joined.ok && joined.error_name == "RestBoom",
         "rest-for-one parent should fail with first child error");

  const sputnik::runtime::RuntimeSchedulerStats stats = scheduler.stats();
  expect(stats.supervisor_rest_for_one_cancellations == 1,
         "rest-for-one stats should count later sibling cancellation");
}

void test_runtime_mutex_non_reentrant_and_contention() {
  sputnik::runtime::RuntimeMutex reentrant_probe;
  const sputnik::runtime::RuntimeMutexResult first_lock =
      reentrant_probe.lock(std::chrono::milliseconds(10));
  expect(first_lock.ok && first_lock.locked, "mutex first lock should succeed");
  const sputnik::runtime::RuntimeMutexResult second_lock =
      reentrant_probe.lock(std::chrono::milliseconds(10));
  expect(!second_lock.ok && second_lock.error_name == "DeadlockError",
         "mutex should reject reentrant lock by same owner");
  const sputnik::runtime::RuntimeMutexResult first_unlock =
      reentrant_probe.unlock();
  expect(first_unlock.ok && first_unlock.unlocked,
         "mutex unlock should release owner");

  sputnik::runtime::RuntimeScheduler scheduler(4);
  sputnik::runtime::RuntimeMutex mutex;
  int counter = 0;
  constexpr int kTasks = 8;
  constexpr int kIterations = 200;

  for (int task = 0; task < kTasks; ++task) {
    scheduler.spawn_task([&mutex, &counter]() {
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        const sputnik::runtime::RuntimeMutexResult lock =
            mutex.lock(std::chrono::milliseconds(1000));
        expect(lock.ok && lock.locked,
               "contended mutex lock should eventually succeed");
        const int next = counter + 1;
        if (iteration % 5 == 0) {
          std::this_thread::yield();
        }
        counter = next;
        const sputnik::runtime::RuntimeMutexResult unlock = mutex.unlock();
        expect(unlock.ok && unlock.unlocked,
               "contended mutex unlock should succeed");
      }
    });
  }

  expect(scheduler.wait_until_idle(std::chrono::milliseconds(3000)),
         "mutex contention tasks should drain");
  expect(counter == kTasks * kIterations,
         "mutex should protect contended counter updates");
  const sputnik::runtime::RuntimeMutexStats stats = mutex.stats();
  expect(stats.locks == kTasks * kIterations &&
             stats.unlocks == kTasks * kIterations && !stats.locked,
         "mutex stats should count balanced lock/unlock operations");
}

void test_runtime_atomic_seq_cst_compare_and_set_visibility() {
  sputnik::runtime::RuntimeAtomic probe(0);
  expect(probe.get() == 0, "atomic get should read initial value");
  expect(probe.compare_and_set(0, 1),
         "atomic compare_and_set should update matching value");
  expect(!probe.compare_and_set(0, 2),
         "atomic compare_and_set should reject stale expected value");
  probe.set(3);
  expect(probe.get() == 3, "atomic set should publish new value");

  sputnik::runtime::RuntimeScheduler scheduler(4);
  sputnik::runtime::RuntimeAtomic counter(0);
  constexpr int kTasks = 8;
  constexpr int kIterations = 500;
  for (int task = 0; task < kTasks; ++task) {
    scheduler.spawn_task([&counter]() {
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        while (true) {
          const std::int64_t current = counter.get();
          if (counter.compare_and_set(current, current + 1)) {
            break;
          }
          std::this_thread::yield();
        }
      }
    });
  }

  expect(scheduler.wait_until_idle(std::chrono::milliseconds(3000)),
         "atomic CAS increment tasks should drain");
  expect(counter.get() == kTasks * kIterations,
         "atomic compare_and_set should preserve all contended increments");
}

void test_runtime_world_heap_tracks_vm_allocations() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"k"};

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 8;
  code.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  code.instructions.push_back(
      {Opcode::MakeList, {{2, false}, {1, false}, {1, false}}});
  code.instructions.push_back(
      {Opcode::MakeTuple, {{3, false}, {1, false}, {1, false}}});
  code.instructions.push_back(
      {Opcode::MakeMap, {{4, false}, {1, false}, {0, false}, {1, false}}});
  code.instructions.push_back(
      {Opcode::MakeClosure,
       {{5, false}, {2, false}, {1, false}, {0, false}, {1, false}}});
  code.instructions.push_back(
      {Opcode::Call,
       {{6, false}, {0, false}, {0, false}, {0, false}, {-1, true}}});
  code.instructions.push_back({Opcode::Return, {{2, false}}});

  BcCode closure_code;
  closure_code.code_id = 2;
  closure_code.kind = CodeKind::Block;
  closure_code.reg_count = 1;
  closure_code.instructions.push_back({Opcode::LoadNull, {{0, false}}});
  closure_code.instructions.push_back({Opcode::Return, {{0, false}}});

  module.classes.push_back(BcClass{});
  module.code_objects = {code, closure_code};

  sputnik::runtime::RuntimeWorld world(module);
  {
    sputnik::runtime::RuntimeWorkerScope worker(11);
    const sputnik::runtime::ExecutionResult exec =
        world.execute(1, {sputnik::runtime::Value::class_object(0)});
    expect(exec.ok(), "VM allocation probe should execute");
    expect(exec.value.is_list(), "VM allocation probe should return list");
    expect(exec.value.as_list()->header.arena_worker_id == 11,
           "VM list should be allocated in current worker arena");

    const sputnik::runtime::RuntimeHeapStats stats = world.heap_stats();
    const sputnik::runtime::RuntimeArenaStats *arena = arena_stats_for(stats, 11);
    expect(arena != nullptr && arena->allocations == 5,
           "VM should allocate list/tuple/map/closure/instance through heap");
    expect(stats.instance_allocations == 1 && stats.array_allocations == 2 &&
               stats.map_allocations == 1 && stats.closure_allocations == 1,
           "world heap stats should include all VM heap object families");
  }

  expect(world.heap_stats().live_objects == 0,
         "VM allocation probe should release returned value after scope");
}

void test_runtime_lifecycle_destroy_opcode_is_idempotent() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "value", "destroy!", "mass"};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant answer;
  answer.kind = ConstantKind::Integer;
  answer.int_value = 42;
  module.const_pool.push_back(answer);

  Constant destroyed_marker;
  destroyed_marker.kind = ConstantKind::Integer;
  destroyed_marker.int_value = 99;
  module.const_pool.push_back(destroyed_marker);

  BcClass box;
  box.class_name_sym_id = 0;
  box.method_range_start = 0;
  box.method_range_count = 2;
  module.classes.push_back(box);

  BcMethod value_method;
  value_method.selector_sym_id = 1;
  value_method.owner_dispatch_ref = 0;
  value_method.signature_blob_id = 0;
  value_method.entry_code_id = 3;
  value_method.flags = 1;
  module.methods.push_back(value_method);

  BcMethod destroy_method;
  destroy_method.selector_sym_id = 2;
  destroy_method.owner_dispatch_ref = 0;
  destroy_method.signature_blob_id = 0;
  destroy_method.entry_code_id = 4;
  destroy_method.flags = 1;
  module.methods.push_back(destroy_method);

  BcCode destroy;
  destroy.code_id = 1;
  destroy.kind = CodeKind::Method;
  destroy.reg_count = 2;
  destroy.instructions.push_back(
      {Opcode::ObjDestroy, {{1, false}, {0, false}}});
  destroy.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode send_after_destroy;
  send_after_destroy.code_id = 2;
  send_after_destroy.kind = CodeKind::Method;
  send_after_destroy.reg_count = 2;
  send_after_destroy.instructions.push_back({Opcode::Send,
                                             {{1, false},
                                              {0, false},
                                              {1, false},
                                              {0, false},
                                              {0, false},
                                              {-1, true},
                                              {0, false}}});
  send_after_destroy.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode body;
  body.code_id = 3;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.instructions.push_back({Opcode::LoadK, {{0, false}, {1, false}}});
  body.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode destroy_body;
  destroy_body.code_id = 4;
  destroy_body.kind = CodeKind::Method;
  destroy_body.reg_count = 3;
  destroy_body.instructions.push_back({Opcode::LoadSelf, {{0, false}}});
  destroy_body.instructions.push_back(
      {Opcode::LoadK, {{1, false}, {2, false}}});
  destroy_body.instructions.push_back(
      {Opcode::StoreIvar, {{0, false}, {3, false}, {1, false}, {0, false}}});
  destroy_body.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {destroy, send_after_destroy, body, destroy_body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->header.class_index = 0;

  const sputnik::runtime::ExecutionResult first = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(first.ok(), "OBJ_DESTROY first execution should succeed");
  expect(first.value.is_bool() && first.value.as_bool(),
         "OBJ_DESTROY should return true for the first destroy");
  expect(instance->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Destroyed,
         "OBJ_DESTROY should transition object to destroyed state");
  expect((instance->header.flags & sputnik::runtime::kObjectFlagDestroyed) != 0U,
         "OBJ_DESTROY should set destroyed flag");
  expect(instance->ivars.find("mass") != instance->ivars.end() &&
             instance->ivars["mass"].is_integer() &&
             instance->ivars["mass"].as_integer() == 99,
         "OBJ_DESTROY should run class-local destroy! body before tombstoning");

  const sputnik::runtime::ExecutionResult second = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(second.ok(), "OBJ_DESTROY second execution should succeed");
  expect(second.value.is_bool() && !second.value.as_bool(),
         "OBJ_DESTROY should return false after object is already destroyed");

  const sputnik::runtime::ExecutionResult send = sputnik::runtime::execute_code(
      module, 2, {sputnik::runtime::Value::instance(instance)});
  expect(!send.ok(), "ordinary send on destroyed object should fail");
  expect(
      send.fault.has_value() &&
          send.fault->error_name == "DestroyedAccessError",
      "ordinary send on destroyed object should report DestroyedAccessError");
}

void test_runtime_lifecycle_dealloc_opcode_tombstones_instance_payload() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"mass"};

  BcCode dealloc;
  dealloc.code_id = 1;
  dealloc.kind = CodeKind::Method;
  dealloc.reg_count = 2;
  dealloc.instructions.push_back(
      {Opcode::ObjDealloc, {{1, false}, {0, false}}});
  dealloc.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode load_ivar;
  load_ivar.code_id = 2;
  load_ivar.kind = CodeKind::Method;
  load_ivar.reg_count = 2;
  load_ivar.instructions.push_back(
      {Opcode::LoadIvar, {{1, false}, {0, false}, {0, false}, {0, false}}});
  load_ivar.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {dealloc, load_ivar};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  instance->header.class_index = 0;
  instance->ivar_storage.push_back(sputnik::runtime::Value::integer(7));
  instance->ivars["mass"] = sputnik::runtime::Value::integer(7);

  const sputnik::runtime::ExecutionResult first = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(first.ok(), "OBJ_DEALLOC first execution should succeed");
  expect(first.value.is_bool() && first.value.as_bool(),
         "OBJ_DEALLOC should return true for first deallocation");
  expect(instance->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "OBJ_DEALLOC should transition object to deallocated state");
  expect((instance->header.flags & sputnik::runtime::kObjectFlagDead) != 0U,
         "OBJ_DEALLOC should set dead flag");
  expect(instance->header.shape != nullptr && instance->header.shape->dead,
         "OBJ_DEALLOC should rewrite shape to DeadShape");
  expect(instance->ivar_storage.empty() && instance->ivars.empty(),
         "OBJ_DEALLOC should release instance ivar payload");

  const sputnik::runtime::ExecutionResult second = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(second.ok(), "OBJ_DEALLOC second execution should succeed");
  expect(second.value.is_bool() && !second.value.as_bool(),
         "OBJ_DEALLOC should return false for already deallocated object");

  const sputnik::runtime::ExecutionResult load = sputnik::runtime::execute_code(
      module, 2, {sputnik::runtime::Value::instance(instance)});
  expect(!load.ok(), "ivar access on deallocated object should fail");
  expect(load.fault.has_value() &&
             load.fault->error_name == "UseAfterFreeError",
         "ivar access on deallocated object should report UseAfterFreeError");
}

void test_runtime_lifecycle_dealloc_clears_collection_payload() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"empty?"};

  BcCode dealloc;
  dealloc.code_id = 1;
  dealloc.kind = CodeKind::Method;
  dealloc.reg_count = 2;
  dealloc.instructions.push_back(
      {Opcode::ObjDealloc, {{1, false}, {0, false}}});
  dealloc.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode builtin_send;
  builtin_send.code_id = 2;
  builtin_send.kind = CodeKind::Method;
  builtin_send.reg_count = 2;
  builtin_send.instructions.push_back({Opcode::Send,
                                       {{1, false},
                                        {0, false},
                                        {0, false},
                                        {0, false},
                                        {0, false},
                                        {-1, true},
                                        {0, false}}});
  builtin_send.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {dealloc, builtin_send};

  sputnik::runtime::Value list = sputnik::runtime::make_list_value(
      {sputnik::runtime::Value::integer(1), sputnik::runtime::Value::integer(2)});
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue> list_ptr =
      list.as_list();

  const sputnik::runtime::ExecutionResult dealloc_result =
      sputnik::runtime::execute_code(module, 1, {list});
  expect(dealloc_result.ok(), "list OBJ_DEALLOC should succeed");
  expect(dealloc_result.value.is_bool() && dealloc_result.value.as_bool(),
         "list OBJ_DEALLOC should return true");
  expect(list_ptr->items.empty(), "list OBJ_DEALLOC should clear items");
  expect(list_ptr->header.lifetime_state ==
             sputnik::runtime::ObjectLifetimeState::Deallocated,
         "list OBJ_DEALLOC should mark list deallocated");

  const sputnik::runtime::ExecutionResult send =
      sputnik::runtime::execute_code(module, 2, {list});
  expect(!send.ok(), "builtin send on deallocated list should fail");
  expect(send.fault.has_value() &&
             send.fault->error_name == "UseAfterFreeError",
         "builtin send on deallocated list should report UseAfterFreeError");
}

void test_runtime_world_define_method_invalidates_send_cache() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "value"};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  Constant two;
  two.kind = ConstantKind::Integer;
  two.int_value = 2;
  module.const_pool.push_back(two);

  BcClass box;
  box.class_name_sym_id = 0;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod original;
  original.selector_sym_id = 1;
  original.owner_dispatch_ref = 0;
  original.signature_blob_id = 0;
  original.entry_code_id = 2;
  original.flags = 1;
  module.methods.push_back(original);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back({Opcode::Send,
                                 {{1, false},
                                  {0, false},
                                  {1, false},
                                  {0, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode body_one;
  body_one.code_id = 2;
  body_one.kind = CodeKind::Method;
  body_one.reg_count = 1;
  body_one.instructions.push_back({Opcode::LoadK, {{0, false}, {1, false}}});
  body_one.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode body_two;
  body_two.code_id = 3;
  body_two.kind = CodeKind::Method;
  body_two.reg_count = 1;
  body_two.instructions.push_back({Opcode::LoadK, {{0, false}, {2, false}}});
  body_two.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body_one, body_two};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);
  expect(world.method_table_size(
             0, sputnik::runtime::MethodTableSide::Instance) == 1,
         "instance method table should include emitted method");
  expect(world.method_table_size(0, sputnik::runtime::MethodTableSide::Class) ==
             0,
         "class method table should be empty for instance-only owner");

  const sputnik::runtime::ExecutionResult before =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(before.ok(), "define_method preflight send failed");
  expect(before.value.is_integer() && before.value.as_integer() == 1,
         "initial method should return original value");

  const std::uint64_t epoch_before = world.world_epoch();
  const std::uint64_t version_before = world.method_version(0);
  BcMethod replacement = original;
  replacement.entry_code_id = 3;
  const sputnik::runtime::ExecutionResult define_result =
      world.define_instance_method(0, replacement);
  expect(define_result.ok(), "runtime define_instance_method failed");
  expect(world.world_epoch() == epoch_before + 1,
         "define_method should bump world epoch");
  expect(world.method_version(0) == version_before + 1,
         "define_method should bump owner method version");
  expect(world.method_table_size(
             0, sputnik::runtime::MethodTableSide::Instance) == 1,
         "method replacement should keep a stable method-table slot");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok(), "define_method post-mutation send failed");
  expect(after.value.is_integer() && after.value.as_integer() == 2,
         "send cache should invalidate after method replacement");
}

void test_runtime_world_include_invalidates_send_cache() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "Older", "Newer", "label"};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant older_path;
  older_path.kind = ConstantKind::Path;
  older_path.items = {1};
  module.const_pool.push_back(older_path);

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  Constant two;
  two.kind = ConstantKind::Integer;
  two.int_value = 2;
  module.const_pool.push_back(two);

  BcClass box;
  box.class_name_sym_id = 0;
  box.method_range_start = 2;
  box.method_range_count = 0;
  box.direct_include_refs.push_back(1);
  module.classes.push_back(box);

  BcClass older;
  older.class_name_sym_id = 1;
  older.method_range_start = 0;
  older.method_range_count = 1;
  older.flags = kClassFlagMixin;
  module.classes.push_back(older);

  BcClass newer;
  newer.class_name_sym_id = 2;
  newer.method_range_start = 1;
  newer.method_range_count = 1;
  newer.flags = kClassFlagMixin;
  module.classes.push_back(newer);

  BcMethod older_method;
  older_method.selector_sym_id = 3;
  older_method.owner_dispatch_ref = 1;
  older_method.signature_blob_id = 0;
  older_method.entry_code_id = 2;
  older_method.flags = 1;
  module.methods.push_back(older_method);

  BcMethod newer_method = older_method;
  newer_method.owner_dispatch_ref = 2;
  newer_method.entry_code_id = 3;
  module.methods.push_back(newer_method);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back({Opcode::Send,
                                 {{1, false},
                                  {0, false},
                                  {3, false},
                                  {0, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode old_body;
  old_body.code_id = 2;
  old_body.kind = CodeKind::Method;
  old_body.reg_count = 1;
  old_body.instructions.push_back({Opcode::LoadK, {{0, false}, {2, false}}});
  old_body.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode new_body;
  new_body.code_id = 3;
  new_body.kind = CodeKind::Method;
  new_body.reg_count = 1;
  new_body.instructions.push_back({Opcode::LoadK, {{0, false}, {3, false}}});
  new_body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, old_body, new_body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);

  const sputnik::runtime::ExecutionResult before =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(before.ok(), "include preflight send failed");
  expect(before.value.is_integer() && before.value.as_integer() == 1,
         "static included mixin should answer before late include");

  const sputnik::runtime::ExecutionResult include_result =
      world.include_mixin(0, 2);
  expect(include_result.ok(), "runtime include_mixin failed");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok(), "include post-mutation send failed");
  expect(after.value.is_integer() && after.value.as_integer() == 2,
         "late include should dominate and invalidate cached dispatch");
}

void test_runtime_world_transaction_replaces_mixin_method_for_cached_class() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "Trait", "value"};
  append_path_const(&module, {});
  const std::uint32_t trait_ref = append_path_const(&module, {1});
  const std::uint32_t one_id = append_integer_const(&module, 1);
  const std::uint32_t two_id = append_integer_const(&module, 2);

  BcClass box;
  box.class_name_sym_id = 0;
  box.direct_include_refs.push_back(trait_ref);
  module.classes.push_back(box);

  BcClass trait;
  trait.class_name_sym_id = 1;
  trait.method_range_start = 0;
  trait.method_range_count = 1;
  trait.flags = kClassFlagMixin;
  module.classes.push_back(trait);

  BcMethod original;
  original.selector_sym_id = 2;
  original.owner_dispatch_ref = 1;
  original.entry_code_id = 2;
  original.flags = 1;
  module.methods.push_back(original);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back(send_instr(1, 0, 2, {}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode body_one;
  body_one.code_id = 2;
  body_one.kind = CodeKind::Method;
  body_one.reg_count = 1;
  body_one.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {one_id, false}}});
  body_one.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode body_two;
  body_two.code_id = 3;
  body_two.kind = CodeKind::Method;
  body_two.reg_count = 1;
  body_two.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {two_id, false}}});
  body_two.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body_one, body_two};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);

  const sputnik::runtime::ExecutionResult before =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(before.ok(), "mixin reopen preflight send failed");
  expect(before.value.is_integer() && before.value.as_integer() == 1,
         "static mixin method should answer before reopen");

  sputnik::runtime::RuntimeWorldTransaction tx;
  tx.target_kind = sputnik::runtime::RuntimeOwnerKind::Mixin;
  tx.target_index = 1;
  BcMethod replacement = original;
  replacement.entry_code_id = 3;
  tx.instance_methods.push_back(replacement);

  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::ExecutionResult committed =
      world.commit_transaction(tx);
  expect(committed.ok(), "mixin reopen transaction should commit");
  expect(world.world_epoch() == epoch_before + 1,
         "mixin reopen should bump world epoch once");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok(), "mixin reopen post-commit send failed");
  expect(after.value.is_integer() && after.value.as_integer() == 2,
         "mixin reopen should invalidate class receiver cache");
}

void test_runtime_world_transaction_rolls_back_on_invalid_include() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "Trait", "Plain", "value"};
  append_path_const(&module, {});
  const std::uint32_t one_id = append_integer_const(&module, 1);

  BcClass box;
  box.class_name_sym_id = 0;
  module.classes.push_back(box);

  BcClass trait;
  trait.class_name_sym_id = 1;
  trait.flags = kClassFlagMixin;
  module.classes.push_back(trait);

  BcClass plain;
  plain.class_name_sym_id = 2;
  module.classes.push_back(plain);

  BcMethod method;
  method.selector_sym_id = 3;
  method.entry_code_id = 2;

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back(send_instr(1, 0, 3, {}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.instructions.push_back({Opcode::LoadK, {{0, false}, {one_id, false}}});
  body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body};

  sputnik::runtime::RuntimeWorld world(module);
  const std::uint64_t epoch_before = world.world_epoch();
  sputnik::runtime::RuntimeWorldTransaction tx;
  tx.target_kind = sputnik::runtime::RuntimeOwnerKind::Class;
  tx.target_index = 0;
  tx.instance_methods.push_back(method);
  tx.include_indices.push_back(2);

  const sputnik::runtime::ExecutionResult failed = world.commit_transaction(tx);
  expect(!failed.ok(), "invalid include transaction should fail");
  expect(failed.fault.has_value() && failed.fault->error_name == "TypeError",
         "invalid include should report TypeError");
  expect(world.world_epoch() == epoch_before,
         "failed transaction should not bump world epoch");

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult send =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(!send.ok(), "rolled-back method should not be visible");
  expect(send.fault.has_value() && send.fault->error_name == "NoMethodError",
         "rolled-back method should leave dispatch unchanged");
}

void test_runtime_world_freeze_rejects_world_mutation_but_keeps_send() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "value"};
  append_path_const(&module, {});
  const std::uint32_t one_id = append_integer_const(&module, 1);
  const std::uint32_t two_id = append_integer_const(&module, 2);

  BcClass box;
  box.class_name_sym_id = 0;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod original;
  original.selector_sym_id = 1;
  original.owner_dispatch_ref = 0;
  original.entry_code_id = 2;
  original.flags = 1;
  module.methods.push_back(original);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back(send_instr(1, 0, 1, {}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode body_one;
  body_one.code_id = 2;
  body_one.kind = CodeKind::Method;
  body_one.reg_count = 1;
  body_one.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {one_id, false}}});
  body_one.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode body_two;
  body_two.code_id = 3;
  body_two.kind = CodeKind::Method;
  body_two.reg_count = 1;
  body_two.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {two_id, false}}});
  body_two.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, body_one, body_two};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  sputnik::runtime::RuntimeWorld world(module);
  const sputnik::runtime::ExecutionResult before =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(before.ok() && before.value.is_integer() &&
             before.value.as_integer() == 1,
         "pre-freeze send should use original method");

  const sputnik::runtime::ExecutionResult frozen = world.freeze_world();
  expect(frozen.ok(), "freeze_world should succeed");
  expect(world.world_state() == sputnik::runtime::RuntimeWorldState::Frozen,
         "world should report frozen state");

  BcMethod replacement = original;
  replacement.entry_code_id = 3;
  const sputnik::runtime::ExecutionResult rejected =
      world.define_instance_method(0, replacement);
  expect(!rejected.ok(), "post-freeze define_method should fail");
  expect(rejected.fault.has_value() &&
             rejected.fault->error_name == "WorldFrozenError",
         "post-freeze mutation should report WorldFrozenError");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok() && after.value.is_integer() &&
             after.value.as_integer() == 1,
         "ordinary send should remain legal after freeze");
}

void test_runtime_world_transaction_rejects_superclass_mismatch() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Parent", "Other", "Child"};
  const std::uint32_t parent_ref = append_path_const(&module, {0});
  const std::uint32_t other_ref = append_path_const(&module, {1});

  BcClass parent;
  parent.class_name_sym_id = 0;
  module.classes.push_back(parent);

  BcClass other;
  other.class_name_sym_id = 1;
  module.classes.push_back(other);

  BcClass child;
  child.class_name_sym_id = 2;
  child.has_superclass_ref = true;
  child.superclass_ref = parent_ref;
  module.classes.push_back(child);

  sputnik::runtime::RuntimeWorld world(module);
  const std::uint64_t epoch_before = world.world_epoch();
  sputnik::runtime::RuntimeWorldTransaction tx;
  tx.target_kind = sputnik::runtime::RuntimeOwnerKind::Class;
  tx.target_index = 2;
  tx.has_superclass_ref = true;
  tx.superclass_ref = other_ref;

  const sputnik::runtime::ExecutionResult failed = world.commit_transaction(tx);
  expect(!failed.ok(), "superclass mismatch transaction should fail");
  expect(failed.fault.has_value() &&
             failed.fault->error_name == "SuperclassMismatchError",
         "superclass mismatch should report SuperclassMismatchError");
  expect(world.world_epoch() == epoch_before,
         "superclass mismatch should not publish transaction");
}

void test_runtime_world_transaction_rejects_include_cycle_before_commit() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"MixA", "MixB"};

  BcClass mix_a;
  mix_a.class_name_sym_id = 0;
  mix_a.flags = kClassFlagMixin;
  module.classes.push_back(mix_a);

  BcClass mix_b;
  mix_b.class_name_sym_id = 1;
  mix_b.flags = kClassFlagMixin;
  module.classes.push_back(mix_b);

  sputnik::runtime::RuntimeWorld world(module);
  sputnik::runtime::RuntimeWorldTransaction first;
  first.target_kind = sputnik::runtime::RuntimeOwnerKind::Mixin;
  first.target_index = 0;
  first.include_indices.push_back(1);
  expect(world.commit_transaction(first).ok(),
         "initial acyclic mixin include should commit");

  const std::uint64_t epoch_before = world.world_epoch();
  sputnik::runtime::RuntimeWorldTransaction cycle;
  cycle.target_kind = sputnik::runtime::RuntimeOwnerKind::Mixin;
  cycle.target_index = 1;
  cycle.include_indices.push_back(0);

  const sputnik::runtime::ExecutionResult failed =
      world.commit_transaction(cycle);
  expect(!failed.ok(), "cyclic include transaction should fail");
  expect(failed.fault.has_value() &&
             failed.fault->error_name == "IncludeCycleError",
         "cyclic include should report IncludeCycleError");
  expect(world.world_epoch() == epoch_before,
         "cyclic include should not bump world epoch");
}

void test_runtime_world_extend_invalidates_class_side_send_cache() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "Older", "Newer", "label"};
  append_path_const(&module, {});
  const std::uint32_t older_ref = append_path_const(&module, {1});
  const std::uint32_t one_id = append_integer_const(&module, 1);
  const std::uint32_t two_id = append_integer_const(&module, 2);

  BcClass box;
  box.class_name_sym_id = 0;
  box.direct_extend_refs.push_back(older_ref);
  module.classes.push_back(box);

  BcClass older;
  older.class_name_sym_id = 1;
  older.method_range_start = 0;
  older.method_range_count = 1;
  older.flags = kClassFlagMixin;
  module.classes.push_back(older);

  BcClass newer;
  newer.class_name_sym_id = 2;
  newer.method_range_start = 1;
  newer.method_range_count = 1;
  newer.flags = kClassFlagMixin;
  module.classes.push_back(newer);

  BcMethod older_method;
  older_method.selector_sym_id = 3;
  older_method.owner_dispatch_ref = 1;
  older_method.entry_code_id = 2;
  older_method.flags = 1;
  module.methods.push_back(older_method);

  BcMethod newer_method = older_method;
  newer_method.owner_dispatch_ref = 2;
  newer_method.entry_code_id = 3;
  module.methods.push_back(newer_method);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 2;
  caller.instructions.push_back(send_instr(1, 0, 3, {}, -1, 0));
  caller.instructions.push_back({Opcode::Return, {{1, false}}});

  BcCode old_body;
  old_body.code_id = 2;
  old_body.kind = CodeKind::Method;
  old_body.reg_count = 1;
  old_body.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {one_id, false}}});
  old_body.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode new_body;
  new_body.code_id = 3;
  new_body.kind = CodeKind::Method;
  new_body.reg_count = 1;
  new_body.instructions.push_back(
      {Opcode::LoadK, {{0, false}, {two_id, false}}});
  new_body.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {caller, old_body, new_body};

  sputnik::runtime::RuntimeWorld world(module);
  const sputnik::runtime::ExecutionResult before =
      world.execute(1, {sputnik::runtime::Value::class_object(0)});
  expect(before.ok(), "extend preflight class-side send failed");
  expect(before.value.is_integer() && before.value.as_integer() == 1,
         "static extend should answer before late extend");

  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::ExecutionResult extended = world.extend_mixin(0, 2);
  expect(extended.ok(), "runtime extend_mixin should commit");
  expect(world.world_epoch() == epoch_before + 1,
         "late extend should bump world epoch");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::class_object(0)});
  expect(after.ok(), "extend post-mutation class-side send failed");
  expect(after.value.is_integer() && after.value.as_integer() == 2,
         "late extend should dominate and invalidate class-side cache");
}

void test_runtime_reflection_mirrors_are_read_only_stable_and_ordered() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.format_version = {1, 0};
  module.language_version = {1, 0};
  module.symbols = {"Box", "Trait", "Later", "zeta", "alpha", "beta"};

  const std::uint32_t package_key = append_string(&module, "sputnik.package");
  const std::uint32_t package_value = append_string(&module, "reflect.demo");
  const std::uint32_t dependency_name = append_string(&module, "dep.core");
  const std::uint32_t export_kind = append_string(&module, "class");
  module.attrs.push_back({package_key, package_value});

  DepEntry dependency;
  dependency.module_name_str_id = dependency_name;
  dependency.required_format = {1, 0};
  dependency.min_language_version = {1, 0};
  module.dependencies.push_back(dependency);
  module.exports.push_back({0, export_kind, 0, 0});

  const std::uint32_t trait_ref = append_path_const(&module, {1});

  BcClass box;
  box.class_name_sym_id = 0;
  box.method_range_start = 0;
  box.method_range_count = 2;
  box.direct_include_refs.push_back(trait_ref);
  module.classes.push_back(box);

  BcClass trait;
  trait.class_name_sym_id = 1;
  trait.method_range_start = 2;
  trait.method_range_count = 1;
  trait.flags = kClassFlagMixin;
  module.classes.push_back(trait);

  BcClass later;
  later.class_name_sym_id = 2;
  later.method_range_start = 3;
  later.method_range_count = 1;
  later.flags = kClassFlagMixin;
  module.classes.push_back(later);

  BcMethod zeta;
  zeta.selector_sym_id = 3;
  zeta.owner_dispatch_ref = 0;
  zeta.entry_code_id = 10;
  zeta.flags = 1;
  module.methods.push_back(zeta);

  BcMethod alpha = zeta;
  alpha.selector_sym_id = 4;
  alpha.entry_code_id = 11;
  module.methods.push_back(alpha);

  BcMethod beta = zeta;
  beta.selector_sym_id = 5;
  beta.owner_dispatch_ref = 1;
  beta.entry_code_id = 12;
  module.methods.push_back(beta);

  BcMethod later_method = zeta;
  later_method.selector_sym_id = 5;
  later_method.owner_dispatch_ref = 2;
  later_method.entry_code_id = 13;
  module.methods.push_back(later_method);

  BcCode zeta_code;
  zeta_code.code_id = 10;
  zeta_code.kind = CodeKind::Method;
  zeta_code.source_spans.push_back(
      {0, 1, {"reflect.s", {20, 3, 100}, {20, 8, 105}}});
  BcCode alpha_code;
  alpha_code.code_id = 11;
  alpha_code.kind = CodeKind::Method;
  alpha_code.source_spans.push_back(
      {0, 1, {"reflect.s", {12, 5, 50}, {12, 10, 55}}});
  BcCode beta_code;
  beta_code.code_id = 12;
  beta_code.kind = CodeKind::Method;
  beta_code.source_spans.push_back(
      {0, 1, {"reflect.s", {30, 3, 150}, {30, 8, 155}}});
  BcCode later_code;
  later_code.code_id = 13;
  later_code.kind = CodeKind::Method;
  later_code.source_spans.push_back(
      {0, 1, {"reflect.s", {40, 3, 200}, {40, 8, 205}}});
  module.code_objects = {zeta_code, alpha_code, beta_code, later_code};

  sputnik::runtime::RuntimeWorld world(module);
  sputnik::runtime::RuntimeWorldMirror snapshot = world.world_mirror();
  expect(snapshot.read_only, "world mirror should advertise read-only state");
  expect(snapshot.package.read_only, "package mirror should be read-only");
  expect(snapshot.package.name == "reflect.demo",
         "package mirror should expose package name attr");
  expect(snapshot.package.dependencies.size() == 1 &&
             snapshot.package.dependencies[0].module_name == "dep.core",
         "package mirror should expose deterministic dependencies");
  expect(snapshot.package.exports.size() == 1 &&
             snapshot.package.exports[0].public_name == "Box",
         "package mirror should expose deterministic exports");
  expect(snapshot.owners.size() == 3, "world mirror should expose all owners");

  std::optional<sputnik::runtime::RuntimeOwnerMirror> box_mirror =
      world.class_mirror(0);
  expect(box_mirror.has_value(), "class mirror should resolve class owner");
  expect(!world.mixin_mirror(0).has_value(),
         "mixin mirror should reject class owner");
  expect(world.mixin_mirror(1).has_value(),
         "mixin mirror should resolve mixin owner");
  expect(box_mirror->read_only, "owner mirror should be read-only");
  expect(box_mirror->kind == sputnik::runtime::RuntimeOwnerKind::Class,
         "owner mirror should report class kind");
  expect(box_mirror->instance_methods.size() == 2,
         "class mirror should expose instance method table");
  expect(box_mirror->instance_methods[0].selector == "alpha" &&
             box_mirror->instance_methods[1].selector == "zeta",
         "method mirrors should be sorted by selector name");
  expect(box_mirror->instance_methods[0].read_only,
         "method mirror should be read-only");
  expect(box_mirror->instance_methods[0].source_location.present &&
             box_mirror->instance_methods[0].source_location.file ==
                 "reflect.s" &&
             box_mirror->instance_methods[0].source_location.line == 12,
         "method mirror should expose source location");
  expect(box_mirror->direct_includes.size() == 1 &&
             box_mirror->direct_includes[0].name == "Trait" &&
             !box_mirror->direct_includes[0].dynamic,
         "class mirror should expose static direct includes");

  snapshot.owners[0].instance_methods.clear();
  expect(world.class_mirror(0)->instance_methods.size() == 2,
         "mutating a mirror copy should not mutate runtime state");

  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::ExecutionResult included = world.include_mixin(0, 2);
  expect(included.ok(), "late include for mirror test should commit");
  std::optional<sputnik::runtime::RuntimeOwnerMirror> after_include =
      world.class_mirror(0);
  expect(after_include.has_value(),
         "class mirror after include should resolve");
  expect(after_include->world_epoch == epoch_before + 1,
         "owner mirror should carry current world epoch");
  expect(after_include->direct_includes.size() == 2 &&
             after_include->direct_includes[1].name == "Later" &&
             after_include->direct_includes[1].dynamic,
         "class mirror should expose late dynamic includes after static ones");
  expect(snapshot.owners[0].direct_includes.size() == 1,
         "old world mirror snapshot should stay stable after mutation");
}

void test_runtime_package_reload_swaps_compatible_package_atomically() {
  const sputnik::pkg::PackageArtifact original =
      make_reload_artifact(make_reload_module(1));
  const sputnik::pkg::PackageArtifact replacement =
      make_reload_artifact(make_reload_module(2));
  sputnik::runtime::RuntimeWorld world(original);
  const sputnik::runtime::RuntimeWatchCursor watch_cursor_before_reload =
      world.watch_cursor();

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult before =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(before.ok() && before.value.is_integer() &&
             before.value.as_integer() == 1,
         "package reload preflight should execute original method body");

  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::RuntimePackageReloadResult reloaded =
      world.reload_package_artifact(replacement);
  expect(reloaded.ok && reloaded.swapped,
         "compatible package reload should swap active package");
  expect(world.world_epoch() == epoch_before + 1,
         "compatible package reload should bump world epoch once");
  expect(world.watch_cursor().source == watch_cursor_before_reload.source,
         "package reload should keep one ordered watch stream per world");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok() && after.value.is_integer() &&
             after.value.as_integer() == 2,
         "package reload should execute replacement method body");
}

void test_runtime_package_reload_commits_trace_atomically() {
  const sputnik::pkg::PackageArtifact original =
      make_reload_artifact(make_reload_module(1));
  const sputnik::pkg::PackageArtifact replacement =
      make_reload_artifact(make_reload_module(2));
  sputnik::runtime::RuntimeWorldOptions options;
  options.record_replay_trace = true;
  options.trace_id = "package-reload-trace";
  options.virtual_time_start = 40;
  sputnik::runtime::RuntimeWorld world(original, std::move(options));

  const sputnik::runtime::RuntimeReplayTrace before = world.replay_trace();
  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::RuntimePackageReloadResult reloaded =
      world.reload_package_artifact(replacement);
  expect(reloaded.ok && reloaded.swapped,
         "trace-enabled package reload should swap the package");

  const sputnik::runtime::RuntimeReplayTrace after = world.replay_trace();
  expect(after.events.size() == before.events.size() + 2U,
         "package reload should publish exactly two trace events");
  expect(after.events[after.events.size() - 2U].name ==
                 "loader.module.load" &&
             after.events.back().name == "world.mutation",
         "package reload trace events should be committed together");
  expect(after.events[after.events.size() - 2U].module_id == "reload.core" &&
             after.events.back().module_id == "reload.core" &&
             after.events[after.events.size() - 2U].world_epoch ==
                 epoch_before + 1U &&
             after.events.back().world_epoch == epoch_before + 1U,
         "package reload events should carry the new module and epoch");

  const sputnik::pkg::PackageArtifact incompatible =
      make_reload_artifact(make_reload_module(3, false));
  const sputnik::runtime::RuntimePackageReloadResult rejected =
      world.reload_package_artifact(incompatible);
  const sputnik::runtime::RuntimeReplayTrace after_rejection =
      world.replay_trace();
  expect(!rejected.ok && !rejected.swapped &&
             after_rejection.events.size() == after.events.size() &&
             world.world_epoch() == epoch_before + 1U,
         "rejected package reload should not append trace or epoch");
}

void test_runtime_package_reload_rejects_incompatible_surface_without_swap() {
  const sputnik::pkg::PackageArtifact original =
      make_reload_artifact(make_reload_module(1));
  const sputnik::pkg::PackageArtifact removed_export =
      make_reload_artifact(make_reload_module(2, false));
  const sputnik::pkg::PackageArtifact arity_change =
      make_reload_artifact(make_reload_module(3, true, true));
  sputnik::runtime::RuntimeWorld world(original);

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::RuntimePackageReloadResult rejected_export =
      world.reload_package_artifact(removed_export);
  expect(!rejected_export.ok && !rejected_export.swapped,
         "export-surface reload should be rejected");
  expect(!rejected_export.diagnostics.empty() &&
             rejected_export.diagnostics[0].error_name ==
                 "ReloadIncompatibleError",
         "export-surface reload should report ReloadIncompatibleError");
  expect(world.world_epoch() == epoch_before,
         "rejected export-surface reload should not bump epoch");

  const sputnik::runtime::RuntimePackageReloadResult rejected_arity =
      world.reload_package_artifact(arity_change);
  expect(!rejected_arity.ok && !rejected_arity.swapped,
         "selector/arity reload should be rejected");
  expect(!rejected_arity.diagnostics.empty() &&
             rejected_arity.diagnostics[0].error_name ==
                 "ReloadIncompatibleError",
         "selector/arity reload should report ReloadIncompatibleError");

  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok() && after.value.is_integer() &&
             after.value.as_integer() == 1,
         "incompatible reload should leave original method body active");
}

void test_runtime_package_reload_rejects_frozen_world_without_swap() {
  const sputnik::pkg::PackageArtifact original =
      make_reload_artifact(make_reload_module(1));
  const sputnik::pkg::PackageArtifact replacement =
      make_reload_artifact(make_reload_module(2));
  sputnik::runtime::RuntimeWorld world(original);

  expect(world.freeze_world().ok(), "freeze before reload should succeed");
  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::RuntimePackageReloadResult reloaded =
      world.reload_package_artifact(replacement);
  expect(!reloaded.ok && !reloaded.swapped,
         "frozen package reload should be rejected");
  expect(!reloaded.diagnostics.empty() &&
             reloaded.diagnostics[0].error_name == "WorldFrozenError",
         "frozen package reload should report WorldFrozenError");
  expect(world.world_epoch() == epoch_before,
         "frozen reload rejection should not bump epoch");

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok() && after.value.is_integer() &&
             after.value.as_integer() == 1,
         "frozen reload rejection should leave original method body active");
}

void test_runtime_package_reload_rolls_back_failed_decode() {
  const sputnik::pkg::PackageArtifact original =
      make_reload_artifact(make_reload_module(1));
  sputnik::pkg::PackageArtifact broken =
      make_reload_artifact(make_reload_module(2));
  broken.modules[0].bytes = {0x00};
  sputnik::runtime::RuntimeWorld world(original);

  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::RuntimePackageReloadResult reloaded =
      world.reload_package_artifact(broken);
  expect(!reloaded.ok && !reloaded.swapped,
         "broken package reload should fail before swap");
  expect(!reloaded.diagnostics.empty() &&
             reloaded.diagnostics[0].error_name == "BytecodeVerificationError",
         "broken package reload should report bytecode verification failure");
  expect(world.world_epoch() == epoch_before,
         "broken reload should not bump epoch");

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok() && after.value.is_integer() &&
             after.value.as_integer() == 1,
         "broken reload should leave original method body active");
}

void test_runtime_package_reload_rejects_unbounded_code_index() {
  const sputnik::pkg::PackageArtifact original =
      make_reload_artifact(make_reload_module(1));
  sputnik::bytecode::BcModule oversized = make_reload_module(2);
  constexpr std::uint32_t oversized_code_id = (1U << 20U) + 1U;
  oversized.methods[0].entry_code_id = oversized_code_id;
  oversized.code_objects[1].code_id = oversized_code_id;
  const sputnik::pkg::PackageArtifact replacement =
      make_reload_artifact(oversized);
  sputnik::runtime::RuntimeWorld world(original);

  const std::uint64_t epoch_before = world.world_epoch();
  const sputnik::runtime::RuntimePackageReloadResult rejected =
      world.reload_package_artifact(replacement);
  expect(!rejected.ok && !rejected.swapped,
         "reload should reject code ids outside the bounded cache range");
  expect(!rejected.diagnostics.empty() &&
             rejected.diagnostics[0].error_name == "PackageReloadError" &&
             rejected.diagnostics[0].module_name == "reload.core",
         "oversized code id should report a package reload diagnostic");
  expect(world.world_epoch() == epoch_before,
         "oversized code id rejection should not bump the world epoch");

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult after =
      world.execute(1, {sputnik::runtime::Value::instance(instance)});
  expect(after.ok() && after.value.is_integer() &&
             after.value.as_integer() == 1,
         "oversized code id rejection should leave the old image active");
}

void test_manual_pattern_deconstruct_protocol_sequence() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Pair", "deconstruct"};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant one;
  one.kind = ConstantKind::Integer;
  one.int_value = 1;
  module.const_pool.push_back(one);

  Constant nine;
  nine.kind = ConstantKind::Integer;
  nine.int_value = 9;
  module.const_pool.push_back(nine);

  Constant zero;
  zero.kind = ConstantKind::Integer;
  zero.int_value = 0;
  module.const_pool.push_back(zero);

  BcClass pair;
  pair.class_name_sym_id = 0;
  pair.method_range_start = 0;
  pair.method_range_count = 1;
  module.classes.push_back(pair);

  BcMethod deconstruct;
  deconstruct.selector_sym_id = 1;
  deconstruct.owner_dispatch_ref = 0;
  deconstruct.signature_blob_id = 0;
  deconstruct.entry_code_id = 2;
  deconstruct.flags = 1;
  module.methods.push_back(deconstruct);

  BcCode probe;
  probe.code_id = 1;
  probe.kind = CodeKind::Method;
  probe.reg_count = 5;
  probe.instructions.push_back(
      {Opcode::PPrepSeq, {{1, false}, {0, false}, {0, false}, {6, false}}});
  probe.instructions.push_back(
      {Opcode::PCheckLenEq, {{1, false}, {2, false}, {6, false}}});
  probe.instructions.push_back(
      {Opcode::PGetIndex, {{2, false}, {1, false}, {0, false}}});
  probe.instructions.push_back(
      {Opcode::PCheckEq, {{2, false}, {1, false}, {6, false}}});
  probe.instructions.push_back(
      {Opcode::PGetIndex, {{3, false}, {1, false}, {1, false}}});
  probe.instructions.push_back({Opcode::Return, {{3, false}}});
  probe.instructions.push_back({Opcode::LoadK, {{4, false}, {3, false}}});
  probe.instructions.push_back({Opcode::Return, {{4, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 4;
  body.instructions.push_back({Opcode::LoadK, {{0, false}, {1, false}}});
  body.instructions.push_back({Opcode::LoadK, {{1, false}, {2, false}}});
  body.instructions.push_back(
      {Opcode::MakeList, {{2, false}, {0, false}, {2, false}}});
  body.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects = {probe, body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(exec.ok(), "sequence deconstruct protocol execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 9,
         "P_PREP_SEQ should use object deconstruct protocol");
}

void test_manual_pattern_deconstruct_protocol_map() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Payload", "deconstruct_keys", "a", "keys"};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant keyset;
  keyset.kind = ConstantKind::KeySet;
  keyset.items = {2};
  module.const_pool.push_back(keyset);

  Constant seven;
  seven.kind = ConstantKind::Integer;
  seven.int_value = 7;
  module.const_pool.push_back(seven);

  Constant zero;
  zero.kind = ConstantKind::Integer;
  zero.int_value = 0;
  module.const_pool.push_back(zero);

  BcClass payload;
  payload.class_name_sym_id = 0;
  payload.method_range_start = 0;
  payload.method_range_count = 1;
  module.classes.push_back(payload);

  BcMethod deconstruct_keys;
  deconstruct_keys.selector_sym_id = 1;
  deconstruct_keys.owner_dispatch_ref = 0;
  deconstruct_keys.signature_blob_id = 0;
  deconstruct_keys.entry_code_id = 2;
  deconstruct_keys.flags = 1;
  deconstruct_keys.params.push_back({3, 0, 0});
  module.methods.push_back(deconstruct_keys);

  BcCode probe;
  probe.code_id = 1;
  probe.kind = CodeKind::Method;
  probe.reg_count = 4;
  probe.instructions.push_back(
      {Opcode::PPrepMap,
       {{1, false}, {0, false}, {1, false}, {0, false}, {4, false}}});
  probe.instructions.push_back(
      {Opcode::PHasKey, {{1, false}, {2, false}, {4, false}}});
  probe.instructions.push_back(
      {Opcode::PGetKey, {{2, false}, {1, false}, {2, false}}});
  probe.instructions.push_back({Opcode::Return, {{2, false}}});
  probe.instructions.push_back({Opcode::LoadK, {{3, false}, {3, false}}});
  probe.instructions.push_back({Opcode::Return, {{3, false}}});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 3;
  body.instructions.push_back({Opcode::LoadK, {{1, false}, {2, false}}});
  body.instructions.push_back(
      {Opcode::MakeMap, {{2, false}, {1, false}, {2, false}, {1, false}}});
  body.instructions.push_back({Opcode::Return, {{2, false}}});
  module.code_objects = {probe, body};

  auto instance =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  instance->class_index = 0;
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(instance)});
  expect(exec.ok(), "map deconstruct_keys protocol execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 7,
         "P_PREP_MAP should use object deconstruct_keys protocol");
}

void test_manual_raise_handler_table_recovers() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Boom"};

  Constant recovered;
  recovered.kind = ConstantKind::Integer;
  recovered.int_value = 42;
  module.const_pool.push_back(recovered);

  BcClass boom;
  boom.class_name_sym_id = 0;
  module.classes.push_back(boom);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 1;
  code.instructions.push_back({Opcode::Raise, {{0, false}}});
  code.instructions.push_back({Opcode::Return, {{0, false}}});
  code.handler_table.push_back({0, 1, 1, 2, 0});

  BcCode handler;
  handler.code_id = 2;
  handler.kind = CodeKind::Rescue;
  handler.reg_count = 2;
  handler.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  handler.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {code, handler};

  auto exception =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  exception->class_index = 0;
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(exception)});
  expect(exec.ok(), "RAISE handler execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "rescue handler should recover with its return value");
}

void test_manual_raise_unwinds_closure_to_outer_handler() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Boom"};

  Constant recovered;
  recovered.kind = ConstantKind::Integer;
  recovered.int_value = 99;
  module.const_pool.push_back(recovered);

  BcClass boom;
  boom.class_name_sym_id = 0;
  module.classes.push_back(boom);

  BcCode outer;
  outer.code_id = 1;
  outer.kind = CodeKind::Method;
  outer.reg_count = 3;
  outer.instructions.push_back(
      {Opcode::MakeClosure, {{1, false}, {2, false}, {0, false}}});
  outer.instructions.push_back({Opcode::Call,
                                {{2, false},
                                 {1, false},
                                 {1, false},
                                 {0, false},
                                 {0, false},
                                 {-1, true},
                                 {0, false}}});
  outer.instructions.push_back({Opcode::Return, {{2, false}}});
  outer.instructions.push_back({Opcode::Return, {{0, false}}});
  outer.handler_table.push_back({1, 2, 3, 3, 0});

  BcCode inner;
  inner.code_id = 2;
  inner.kind = CodeKind::Block;
  inner.reg_count = 1;
  inner.instructions.push_back({Opcode::Raise, {{0, false}}});
  inner.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode handler;
  handler.code_id = 3;
  handler.kind = CodeKind::Rescue;
  handler.reg_count = 2;
  handler.instructions.push_back({Opcode::LoadK, {{1, false}, {0, false}}});
  handler.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {outer, inner, handler};

  auto exception =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  exception->class_index = 0;
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(exception)});
  expect(exec.ok(), "closure RAISE unwind execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 99,
         "outer handler should catch exception from active closure call");
}

void test_manual_raise_unwinds_method_send_to_outer_handler() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Box", "explode"};

  Constant empty_signature;
  empty_signature.kind = ConstantKind::Path;
  module.const_pool.push_back(empty_signature);

  Constant recovered;
  recovered.kind = ConstantKind::Integer;
  recovered.int_value = 17;
  module.const_pool.push_back(recovered);

  BcClass box;
  box.class_name_sym_id = 0;
  box.method_range_start = 0;
  box.method_range_count = 1;
  module.classes.push_back(box);

  BcMethod explode;
  explode.selector_sym_id = 1;
  explode.owner_dispatch_ref = 0;
  explode.signature_blob_id = 0;
  explode.entry_code_id = 2;
  explode.flags = 1;
  module.methods.push_back(explode);

  BcCode caller;
  caller.code_id = 1;
  caller.kind = CodeKind::Method;
  caller.reg_count = 3;
  caller.instructions.push_back({Opcode::Send,
                                 {{2, false},
                                  {0, false},
                                  {1, false},
                                  {0, false},
                                  {0, false},
                                  {-1, true},
                                  {0, false}}});
  caller.instructions.push_back({Opcode::Return, {{2, false}}});
  caller.instructions.push_back({Opcode::Return, {{0, false}}});
  caller.handler_table.push_back({0, 1, 2, 3, 0});

  BcCode body;
  body.code_id = 2;
  body.kind = CodeKind::Method;
  body.reg_count = 1;
  body.instructions.push_back({Opcode::LoadSelf, {{0, false}}});
  body.instructions.push_back({Opcode::Raise, {{0, false}}});
  body.instructions.push_back({Opcode::Return, {{0, false}}});

  BcCode handler;
  handler.code_id = 3;
  handler.kind = CodeKind::Rescue;
  handler.reg_count = 2;
  handler.instructions.push_back({Opcode::LoadK, {{1, false}, {1, false}}});
  handler.instructions.push_back({Opcode::Return, {{1, false}}});
  module.code_objects = {caller, body, handler};

  auto receiver =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  receiver->class_index = 0;
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(receiver)});
  expect(exec.ok(), "method SEND RAISE unwind execution failed");
  expect(exec.value.is_integer() && exec.value.as_integer() == 17,
         "outer handler should catch exception from active method SEND");
}

void test_manual_raise_unhandled_fault_trace() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Boom"};

  BcClass boom;
  boom.class_name_sym_id = 0;
  module.classes.push_back(boom);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 1;
  code.instructions.push_back({Opcode::Raise, {{0, false}}});
  code.source_spans.push_back({0, 1, {"raise.s", {3, 5, 10}, {3, 15, 20}}});
  module.code_objects.push_back(code);

  auto exception =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  exception->class_index = 0;
  const sputnik::runtime::ExecutionResult exec = sputnik::runtime::execute_code(
      module, 1, {sputnik::runtime::Value::instance(exception)});
  expect(!exec.ok(), "unhandled RAISE should fail");
  expect(exec.fault.has_value() && exec.fault->error_name == "Boom",
         "unhandled RAISE should use exception class name");
  expect(!exec.fault->trace.empty() && exec.fault->trace[0].code_id == 1 &&
             exec.fault->trace[0].pc == 0 && exec.fault->trace[0].line == 3,
         "unhandled RAISE should include source trace frame");
  expect(exec.fault->trace[0].byte_start == 10 &&
             exec.fault->trace[0].byte_end == 20 &&
             exec.fault->trace[0].column == 5 &&
             exec.fault->trace[0].column_end == 15 &&
             exec.fault->trace[0].generated_kind == "direct",
         "unhandled RAISE should include structured source-map span");
  expect(exec.fault->trace_text.find("Boom:") != std::string::npos &&
             exec.fault->trace_text.find("c1:0") != std::string::npos,
         "unhandled RAISE should include human-readable trace text");
}

void test_source_try_rescue_ensure_execution() {
  const std::string binding_source = "try:\n"
                                     "  raise \"boom\"\n"
                                     "rescue |e|:\n"
                                     "  e\n";
  const sputnik::bytecode::EmitResult binding_emit = emit_ok(binding_source);
  const sputnik::bytecode::DecodeResult binding_decoded =
      sputnik::bytecode::deserialize_module(
          sputnik::bytecode::serialize_module(binding_emit.module));
  expect(binding_decoded.ok(),
         sputnik::bytecode::verify_errors_to_json(binding_decoded.errors));
  const sputnik::runtime::ExecutionResult binding_exec =
      sputnik::runtime::execute_code(binding_decoded.module,
                                   binding_decoded.module.init.entry_code_id);
  expect(binding_exec.ok(), "try rescue binding execution failed");
  expect(string_value_text_or_die(binding_exec.value, binding_decoded.module,
                                  binding_exec) == "boom",
         "rescue binding should receive raised value");
  const sputnik::runtime::ExecutionLocal *binding_local =
      execution_local_by_name(binding_exec, "e");
  expect(binding_local != nullptr && binding_local->initialized,
         "rescue binding appears initialized in execution locals");

  sputnik::runtime::ExecutionResult typed_rescue =
      execute_emitted_init("class Boom\n"
                           "try:\n"
                           "  raise Boom()\n"
                           "rescue Boom:\n"
                           "  7\n");
  expect(typed_rescue.ok(), "typed rescue execution failed");
  expect(typed_rescue.value.is_integer() &&
             typed_rescue.value.as_integer() == 7,
         "typed rescue matcher should catch matching class instances");

  sputnik::runtime::ExecutionResult normal_ensure =
      execute_emitted_init("x = 0\n"
                           "try:\n"
                           "  5\n"
                           "ensure:\n"
                           "  x = 9\n");
  expect(normal_ensure.ok(), "normal ensure execution failed");
  expect(normal_ensure.value.is_integer() &&
             normal_ensure.value.as_integer() == 5,
         "ensure must not replace normal try result");
  const sputnik::runtime::ExecutionLocal *x_local =
      execution_local_by_name(normal_ensure, "x");
  expect(x_local != nullptr && x_local->value.is_integer() &&
             x_local->value.as_integer() == 9,
         "ensure normal path side effect is visible");

  sputnik::runtime::ExecutionResult nested_ensure =
      execute_emitted_init("x = 0\n"
                           "try:\n"
                           "  try:\n"
                           "    raise \"boom\"\n"
                           "  ensure:\n"
                           "    x = 9\n"
                           "rescue:\n"
                           "  x\n");
  expect(nested_ensure.ok(), "nested ensure rethrow execution failed");
  expect(nested_ensure.value.is_integer() &&
             nested_ensure.value.as_integer() == 9,
         "ensure must run before exception continues to outer rescue");

  sputnik::runtime::ExecutionResult break_ensure =
      execute_emitted_init("x = 0\n"
                           "loop:\n"
                           "  try:\n"
                           "    break 5\n"
                           "  ensure:\n"
                           "    x = 9\n");
  expect(break_ensure.ok(), "break ensure execution failed");
  expect(break_ensure.value.is_integer() &&
             break_ensure.value.as_integer() == 5,
         "break value should survive ensure");
  const sputnik::runtime::ExecutionLocal *break_x_local =
      execution_local_by_name(break_ensure, "x");
  expect(break_x_local != nullptr && break_x_local->value.is_integer() &&
             break_x_local->value.as_integer() == 9,
         "ensure must run before break exits protected body");
}

void test_native_error_inherited_rescue_execution() {
  for (const auto &constructor : {"NotImplementedError", "NotImplementedError.new"}) {
    const std::string source =
        "try:\n"
        "  raise " + std::string(constructor) + "(\"pending\")\n"
        "rescue Exception |e|:\n"
        "  if NotImplementedError === e and e.message == \"pending\":\n"
        "    7\n"
        "  else:\n"
        "    0\n";
    const auto result = execute_emitted_init(source);
    expect(result.ok() && result.value.is_integer() && result.value.as_integer() == 7,
           "NotImplementedError constructors preserve message and inherit Exception");
  }

  sputnik::runtime::ExecutionResult inherited =
      execute_emitted_init("try:\n"
                           "  raise JsonParseError(\"bad json\")\n"
                           "rescue JsonError |e|:\n"
                           "  if JsonError === e and JsonParseError === e:\n"
                           "    7\n"
                           "  else:\n"
                           "    0\n");
  expect(inherited.ok() && inherited.value.is_integer() &&
             inherited.value.as_integer() == 7,
         "native parent error class should catch registered subclass");

  sputnik::runtime::ExecutionResult sibling =
      execute_emitted_init("try:\n"
                           "  try:\n"
                           "    raise JsonParseError(\"bad json\")\n"
                           "  rescue JsonGenerateError:\n"
                           "    0\n"
                           "rescue JsonError:\n"
                           "  7\n");
  expect(sibling.ok() && sibling.value.is_integer() &&
             sibling.value.as_integer() == 7,
         "native sibling error class should not catch");

  sputnik::runtime::ExecutionResult url =
      execute_emitted_init("try:\n"
                           "  raise UrlParseError(\"bad url\")\n"
                           "rescue UrlError |e|:\n"
                           "  if UrlError === e and UrlParseError === e:\n"
                           "    7\n"
                           "  else:\n"
                           "    0\n");
  expect(url.ok() && url.value.is_integer() && url.value.as_integer() == 7,
         "URL parent error class should catch registered subclass");

  sputnik::runtime::ExecutionResult root =
      execute_emitted_init("try:\n"
                           "  raise TypeError(\"bad type\")\n"
                           "rescue Exception:\n"
                           "  7\n");
  expect(root.ok() && root.value.is_integer() && root.value.as_integer() == 7,
         "Exception should catch existing native error classes");

  sputnik::runtime::RuntimeErrorRegistry package_errors;
  package_errors.register_error("Sqlite3.Error", "NativeError");
  package_errors.register_error("Sqlite3.StepError", "Sqlite3.Error");
  package_errors.register_error("Sqlite3.ConstraintError", "Sqlite3.StepError");
  sputnik::runtime::ExecutionResult qualified = execute_emitted_init_with_errors(
      "try:\n"
      "  raise Sqlite3.ConstraintError(\"constraint\")\n"
      "rescue Sqlite3.StepError |e|:\n"
      "  if Sqlite3.Error === e and Sqlite3.ConstraintError === e:\n"
      "    7\n"
      "  else:\n"
      "    0\n",
      package_errors);
  expect(qualified.ok() && qualified.value.is_integer() &&
             qualified.value.as_integer() == 7,
         "qualified native package error class should resolve and rescue");
}

void test_source_declared_error_ancestry_execution() {
  const sputnik::runtime::ExecutionResult rich = execute_emitted_init(
      "class OrmError < Exception\n"
      "class ValidationError < OrmError\n"
      "try:\n"
      "  raise ValidationError()\n"
      "rescue Exception |e|:\n"
      "  if OrmError === e and ValidationError === e:\n"
      "    if NativeError === e:\n"
      "      0\n"
      "    else:\n"
      "      7\n"
      "  else:\n"
      "    0\n");
  expect(rich.ok() && rich.value.is_integer() && rich.value.as_integer() == 7,
         "Exception ancestry should classify rich Sputnik error classes");

  const sputnik::runtime::ExecutionResult unhandled = execute_emitted_init(
      "class DetailedError < Exception:\n"
      "  attr message\n"
      "  def init(@message)\n"
      "raise DetailedError(\"query failed\")\n");
  expect(!unhandled.ok() && unhandled.fault.has_value() &&
             unhandled.fault->error_name == "DetailedError" &&
             unhandled.fault->message == "query failed",
         "unhandled source-declared exceptions preserve their message");

  sputnik::bytecode::EmitResult linked_emit = emit_ok(
      "class PackageError < Exception\n"
      "class ImportedChild < PackageError\n"
      "try:\n"
      "  raise ImportedChild()\n"
      "rescue Exception:\n"
      "  9\n");
  expect(linked_emit.module.classes.size() >= 2U,
         "linked ancestry probe emits both classes");
  linked_emit.module.classes[1].flags = 0U;
  const sputnik::runtime::ExecutionResult linked = sputnik::runtime::execute_code(
      linked_emit.module, linked_emit.module.init.entry_code_id);
  expect(linked.ok() && linked.value.is_integer() &&
             linked.value.as_integer() == 9,
         "runtime derives error ancestry through a linked superclass");

  const sputnik::runtime::ExecutionResult native = execute_emitted_init(
      "package sqlite3\n"
      "class Error < NativeError\n"
      "class StepError < Error\n"
      "try:\n"
      "  raise StepError(\"step failed\")\n"
      "rescue Error |e|:\n"
      "  if Exception === e and NativeError === e and StepError === e and "
      "e.message == \"step failed\":\n"
      "    7\n"
      "  else:\n"
      "    0\n");
  expect(native.ok() && native.value.is_integer() &&
             native.value.as_integer() == 7,
         "NativeError ancestry should register, construct, and match errors");
}

void test_source_throw_catch_execution() {
  sputnik::runtime::ExecutionResult deep =
      execute_emitted_init("def deep_nested_code():\n"
                           "  throw :enough, 42\n"
                           "\n"
                           "catch(:enough):\n"
                           "  deep_nested_code()\n");
  expect(deep.ok(), "deep throw/catch execution failed");
  expect(deep.value.is_integer() && deep.value.as_integer() == 42,
         "catch should return thrown payload from deep call");

  sputnik::runtime::ExecutionResult bare =
      execute_emitted_init("catch :enough:\n"
                           "  throw :enough, 7\n");
  expect(bare.ok(), "bare catch execution failed");
  expect(bare.value.is_integer() && bare.value.as_integer() == 7,
         "bare catch should return thrown payload");

  sputnik::runtime::ExecutionResult null_payload =
      execute_emitted_init("catch :enough:\n"
                           "  throw :enough\n");
  expect(null_payload.ok(), "throw without payload execution failed");
  expect(null_payload.value.is_null(),
         "throw without payload should deliver null");

  sputnik::runtime::ExecutionResult evaluated_tag_once =
      execute_emitted_init("tag = :enough\n"
                           "catch tag:\n"
                           "  tag = :other\n"
                           "  throw :enough, 21\n");
  expect(evaluated_tag_once.ok(), "catch tag snapshot execution failed");
  expect(evaluated_tag_once.value.is_integer() &&
             evaluated_tag_once.value.as_integer() == 21,
         "catch should use tag value evaluated before body");

  sputnik::runtime::ExecutionResult nested =
      execute_emitted_init("catch :outer:\n"
                           "  catch :inner:\n"
                           "    throw :outer, 33\n");
  expect(nested.ok(), "mismatched inner catch execution failed");
  expect(nested.value.is_integer() && nested.value.as_integer() == 33,
         "mismatched catch should continue to outer matching catch");

  sputnik::runtime::ExecutionResult not_rescued =
      execute_emitted_init("catch :enough:\n"
                           "  try:\n"
                           "    throw :enough, 17\n"
                           "  rescue:\n"
                           "    99\n");
  expect(not_rescued.ok(), "throw through rescue execution failed");
  expect(not_rescued.value.is_integer() && not_rescued.value.as_integer() == 17,
         "rescue must not catch throw/catch control flow");

  sputnik::runtime::ExecutionResult ensure_result =
      execute_emitted_init("x = 0\n"
                           "y = 0\n"
                           "res = catch :enough:\n"
                           "  try:\n"
                           "    throw :enough, 11\n"
                           "  ensure:\n"
                           "    x = 5\n"
                           "    y = 1 + 2\n"
                           "res + x + y\n");
  expect(ensure_result.ok(), "throw through ensure execution failed");
  expect(ensure_result.value.is_integer() &&
             ensure_result.value.as_integer() == 19,
         "ensure should run before matching catch resumes");

  sputnik::runtime::ExecutionResult unhandled =
      execute_emitted_init("throw :missing, 1\n");
  expect(!unhandled.ok(), "unhandled throw should fail");
  expect(unhandled.fault.has_value() &&
             unhandled.fault->error_name == "UncaughtThrowError",
         "unhandled throw should report UncaughtThrowError");

  const sputnik::runtime::ExecutionResult worker_throw = execute_emitted_init(
      "try:\n"
      "  catch :worker:\n"
      "    [1].threaded(1).map: throw :worker, 1\n"
      "rescue UncaughtThrowError:\n"
      "  42\n");
  expect(worker_throw.ok() && worker_throw.value.is_integer() &&
             worker_throw.value.as_integer() == 42,
         "worker throw must become a rescuable error outside the caller catch scope");

  const sputnik::runtime::ExecutionResult worker_raise = execute_emitted_init(
      "try:\n"
      "  [1].threaded(1).map: raise ValueError(\"worker\")\n"
      "rescue ValueError:\n"
      "  42\n");
  expect(worker_raise.ok() && worker_raise.value.is_integer() &&
             worker_raise.value.as_integer() == 42,
         "detached worker exceptions must be rescuable by the caller");
}

void test_manual_ensure_suppresses_pending_exception() {
  using namespace sputnik::bytecode;

  BcModule module;
  module.symbols = {"Primary", "Cleanup"};

  BcClass primary_class;
  primary_class.class_name_sym_id = 0;
  module.classes.push_back(primary_class);
  BcClass cleanup_class;
  cleanup_class.class_name_sym_id = 1;
  module.classes.push_back(cleanup_class);

  BcCode code;
  code.code_id = 1;
  code.kind = CodeKind::Method;
  code.reg_count = 2;
  code.instructions.push_back({Opcode::Raise, {{0, false}}});
  code.instructions.push_back({Opcode::LoadNull, {{0, false}}});
  code.instructions.push_back({Opcode::Return, {{0, false}}});
  code.handler_table.push_back(
      {0, 1, 1, 2, handler_flags(kHandlerKindEnsure, 0, 0)});

  BcCode ensure;
  ensure.code_id = 2;
  ensure.kind = CodeKind::Ensure;
  ensure.reg_count = 2;
  ensure.instructions.push_back({Opcode::Raise, {{1, false}}});
  ensure.instructions.push_back({Opcode::LoadNull, {{0, false}}});
  ensure.instructions.push_back({Opcode::Return, {{0, false}}});
  module.code_objects = {code, ensure};

  auto primary =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  primary->class_index = 0;
  auto cleanup =
      sputnik::runtime::make_intrusive<sputnik::runtime::InstanceValue>();
  cleanup->class_index = 1;
  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(module, 1,
                                   {sputnik::runtime::Value::instance(primary),
                                    sputnik::runtime::Value::instance(cleanup)});
  expect(!exec.ok() && exec.fault.has_value() &&
             exec.fault->error_name == "Cleanup",
         "cleanup exception should replace pending exception");

  const auto suppressed = cleanup->ivars.find("suppressed_exceptions");
  expect(suppressed != cleanup->ivars.end() && suppressed->second.is_list(),
         "cleanup exception should keep suppressed exceptions");
  const sputnik::runtime::IntrusivePtr<sputnik::runtime::ListValue>
      suppressed_list = suppressed->second.as_list();
  expect(suppressed_list != nullptr && suppressed_list->items.size() == 1,
         "one pending exception should be suppressed");
  expect(suppressed_list->items[0].is_instance_object() &&
             suppressed_list->items[0].as_instance_object() == primary,
         "suppressed exception preserves original pending exception");
}

void test_runtime_io_v2_source_surface() {
  sputnik::runtime::ExecutionResult buffer = execute_emitted_init(
      "buf = io.ByteBuffer(4)\n"
      "buf.put!(65)\n"
      "buf.put!(66)\n"
      "buf.flip!()\n"
      "[buf.get!(), buf.remaining(), buf.bytes().hex()]\n");
  expect(buffer.ok(),
         "ByteBuffer v2 source execution failed: " +
             (buffer.fault.has_value()
                  ? buffer.fault->error_name + " " + buffer.fault->message
                  : std::string{}));
  expect(buffer.value.is_list(), "ByteBuffer source result should be Array");
  const auto buffer_items = buffer.value.as_list()->items;
  const bool buffer_hex_matches =
      buffer_items.size() == 3 && buffer_items[2].is_string() &&
      (buffer_items[2].is_heap_string()
           ? (buffer_items[2].as_heap_string() != nullptr &&
              buffer_items[2].as_heap_string()->text == "42")
           : (buffer_items[2].as_string().string_id <
                  buffer.runtime_strings.size() &&
              buffer.runtime_strings[buffer_items[2].as_string().string_id] ==
                  "42"));
  expect(
      buffer_items.size() == 3 && buffer_items[0].is_integer() &&
          buffer_items[0].as_integer() == 65 && buffer_items[1].is_integer() &&
          buffer_items[1].as_integer() == 1 && buffer_hex_matches,
      "ByteBuffer v2 source contract mismatch");

  sputnik::runtime::ExecutionResult path =
      execute_emitted_init("p = fs.Path(\"/tmp\") / \"sputnik.txt\"\n"
                           "[p.basename(), p.extname(), p.absolute?()]\n");
  expect(path.ok(), "Path v2 source execution failed");
  expect(path.value.is_list(), "Path source result should be Array");
  const auto path_items = path.value.as_list()->items;
  expect(path_items.size() == 3 && path_items[0].is_string() &&
             path_items[1].is_string() && path_items[2].is_bool() &&
             path_items[2].as_bool(),
         "Path v2 source contract mismatch");

  sputnik::runtime::ExecutionResult endpoint =
      execute_emitted_init("a = net.Endpoint.new(\"localhost\", 80)\n"
                           "b = net.Endpoint.parse(\"127.0.0.1:8080\")\n"
                           "types = [net.tcp, net.udp, net.http]\n"
                           "http_types = [net.http.RequestBody, "
                           "net.http.ServerRequest, net.http.ServerResponse, "
                           "net.http.json, net.http.form]\n"
                           "[a.host(), a.port(), b.to_str(), types.count, "
                           "http_types.count]\n");
  expect(endpoint.ok(),
         "Endpoint source execution failed: " +
             (endpoint.fault.has_value()
                  ? endpoint.fault->error_name + " " + endpoint.fault->message
                  : std::string{}));
  expect(endpoint.value.is_list(), "Endpoint source result should be Array");
  const auto endpoint_items = endpoint.value.as_list()->items;
  expect(endpoint_items.size() == 5 && endpoint_items[0].is_string() &&
             endpoint_items[1].is_integer() &&
             endpoint_items[1].as_integer() == 80 &&
             endpoint_items[2].is_string() && endpoint_items[3].is_integer() &&
             endpoint_items[3].as_integer() == 3 &&
             endpoint_items[4].is_integer() &&
             endpoint_items[4].as_integer() == 5,
         "Endpoint source contract mismatch");

  sputnik::runtime::ExecutionResult udp_family =
      execute_emitted_init("net.udp.open(family: :unix)\n");
  expect(!udp_family.ok() && udp_family.fault.has_value() &&
             udp_family.fault->error_name == "ArgumentError",
         "UDP open source validation should reject unsupported family");
  sputnik::runtime::ExecutionResult udp_endpoint =
      execute_emitted_init("net.udp.bind(\"127.0.0.1\", 70000)\n");
  expect(!udp_endpoint.ok() && udp_endpoint.fault.has_value() &&
             udp_endpoint.fault->error_name == "ArgumentError",
         "UDP bind source validation should reject invalid endpoint");
  sputnik::runtime::ExecutionResult tcp_timeout =
      execute_emitted_init("endpoint = net.Endpoint.new(\"127.0.0.1\", 1)\n"
                           "net.tcp.connect(endpoint, timeout: -1)\n");
  expect(!tcp_timeout.ok() && tcp_timeout.fault.has_value() &&
             tcp_timeout.fault->error_name == "ArgumentError",
         "TCP connect source validation should reject invalid timeout");
  sputnik::runtime::ExecutionResult tcp_backlog =
      execute_emitted_init("net.tcp.listen(\"127.0.0.1\", 0, backlog: 0)\n");
  expect(!tcp_backlog.ok() && tcp_backlog.fault.has_value() &&
             tcp_backlog.fault->error_name == "ArgumentError",
         "TCP listen source validation should reject invalid backlog");

  sputnik::runtime::ExecutionResult pipe =
      execute_emitted_init("pair = io.Pipe.new(capacity: 2)\n"
                           "r = pair[0]\n"
                           "w = pair[1]\n"
                           "a = w.try_write!(\"abc\")\n"
                           "buf = io.ByteBuffer(2)\n"
                           "b = r.read!(buf)\n"
                           "w.close!()\n"
                           "buf.clear!()\n"
                           "c = r.read!(buf)\n"
                           "buf.clear!()\n"
                           "d = r.read!(buf)\n"
                           "[a, b, c, d]\n");
  expect(pipe.ok(), "Pipe v2 source execution failed");
  expect(pipe.value.is_list(), "Pipe source result should be Array");
  const auto pipe_items = pipe.value.as_list()->items;
  expect(pipe_items.size() == 4 && pipe_items[0].as_integer() == 2 &&
             pipe_items[1].as_integer() == 2 &&
             pipe_items[2].as_integer() == 0 && pipe_items[3].as_integer() == 0,
         "Pipe v2 source contract mismatch");

  const std::string file_path =
      "/tmp/sputnik_vm_io_" + std::to_string(::getpid()) + ".txt";
  sputnik::runtime::ExecutionResult file =
      execute_emitted_init("path = \"" + file_path +
                           "\"\n"
                           "fs.write_bytes(path, \"abc\")\n"
                           "fs.write_text(path, \"hello\")\n"
                           "meta = fs.metadata(path)\n"
                           "fs.File.open(path, :read) |f|:\n"
                           "  [fs.exists?(path), fs.file?(path), "
                           "fs.dir?(path), meta.file?(), meta.dir?(), "
                           "meta.size(), fs.read_text(path), "
                           "fs.read_bytes(path, limit: 5).to_str(), "
                           "f.size!(), f.read_all!().to_str(), "
                           "f.path().to_str() == path, f.mode() == :read, "
                           "f.closed?(), f.close!(), f.closed?()]\n");
  expect(file.ok(), "File v2 source execution failed");
  expect(file.value.is_list(), "File source result should be Array");
  const auto file_items = file.value.as_list()->items;
  expect(file_items.size() == 15, "File v2 source result shape mismatch");
  expect(file_items[0].is_bool() && file_items[0].as_bool() &&
             file_items[1].is_bool() && file_items[1].as_bool() &&
             file_items[2].is_bool() && !file_items[2].as_bool() &&
             file_items[3].is_bool() && file_items[3].as_bool() &&
             file_items[4].is_bool() && !file_items[4].as_bool(),
         "File v2 source filesystem predicates mismatch");
  expect(file_items[5].is_integer() && file_items[5].as_integer() == 5 &&
             file_items[6].is_string() && file_items[7].is_string() &&
             file_items[8].is_integer() && file_items[8].as_integer() == 5 &&
             file_items[9].is_string(),
         "File v2 source read/metadata mismatch");
  expect(file_items[10].is_bool() && file_items[10].as_bool(),
         "File v2 source fs.File.path mismatch");
  expect(file_items[11].is_bool() && file_items[11].as_bool(),
         "File v2 source fs.File.mode mismatch");
  expect(file_items[12].is_bool() && !file_items[12].as_bool() &&
             file_items[13].is_null() && file_items[14].is_bool() &&
             file_items[14].as_bool(),
         "File v2 source fs.File lifecycle mismatch");

  const std::string copy_path = file_path + ".copy";
  const std::string renamed_path = file_path + ".renamed";
  ::unlink(copy_path.c_str());
  ::unlink(renamed_path.c_str());
  sputnik::runtime::ExecutionResult moves =
      execute_emitted_init("source = \"" + file_path +
                           "\"\n"
                           "copy = \"" +
                           copy_path +
                           "\"\n"
                           "renamed = \"" +
                           renamed_path +
                           "\"\n"
                           "count = fs.copy(source, copy)\n"
                           "fs.rename(copy, renamed)\n"
                           "text = fs.read_text(renamed)\n"
                           "fs.remove(renamed)\n"
                           "[count, text, fs.exists?(renamed)]\n");
  expect(moves.ok(), "File move source execution failed");
  expect(moves.value.is_list(), "File move result should be Array");
  const auto move_items = moves.value.as_list()->items;
  expect(move_items.size() == 3 && move_items[0].is_integer() &&
             move_items[0].as_integer() == 5 && move_items[1].is_string() &&
             move_items[2].is_bool() && !move_items[2].as_bool(),
         "File move source contract mismatch");
  ::unlink(copy_path.c_str());
  ::unlink(renamed_path.c_str());
  ::unlink(file_path.c_str());

  const std::string dir_path =
      "/tmp/sputnik_vm_io_dir_" + std::to_string(::getpid());
  const std::string parent_path = dir_path + "/a";
  const std::string nested_path = parent_path + "/b";
  ::rmdir(nested_path.c_str());
  ::rmdir(parent_path.c_str());
  ::rmdir(dir_path.c_str());
  sputnik::runtime::ExecutionResult dirs =
      execute_emitted_init("root = \"" + dir_path +
                           "\"\n"
                           "parent = \"" +
                           parent_path +
                           "\"\n"
                           "nested = \"" +
                           nested_path +
                           "\"\n"
                           "fs.mkdir(root)\n"
                           "fs.mkdir_p(nested)\n"
                           "a = fs.dir?(root)\n"
                           "b = fs.dir?(nested)\n"
                           "fs.remove(nested)\n"
                           "fs.remove(parent)\n"
                           "fs.remove(root)\n"
                           "[a, b, fs.exists?(root)]\n");
  expect(dirs.ok(), "Directory v2 source execution failed");
  expect(dirs.value.is_list(), "Directory source result should be Array");
  const auto dir_items = dirs.value.as_list()->items;
  expect(dir_items.size() == 3 && dir_items[0].is_bool() &&
             dir_items[0].as_bool() && dir_items[1].is_bool() &&
             dir_items[1].as_bool() && dir_items[2].is_bool() &&
             !dir_items[2].as_bool(),
         "Directory source contract mismatch");
  ::rmdir(nested_path.c_str());
  ::rmdir(parent_path.c_str());
  ::rmdir(dir_path.c_str());
}

void test_runtime_io_v2_policy_and_replay() {
  const std::string file_path =
      "/tmp/sputnik_vm_io_policy_" + std::to_string(::getpid()) + ".txt";
  {
    std::ofstream output(file_path, std::ios::binary | std::ios::trunc);
    output << "policy";
  }

  sputnik::bytecode::EmitResult emitted =
      emit_ok("fs.read_bytes(\"" + file_path + "\").count()\n");
  emitted.module.capabilities.push_back(
      sputnik::capability::make_capability("fs.read", file_path));

  sputnik::runtime::RuntimeWorldOptions allowed_options;
  allowed_options.enforce_effects = true;
  allowed_options.allowed_effects = {"fs"};
  allowed_options.capability_grants.push_back(
      sputnik::capability::make_capability("fs.read", file_path));
  allowed_options.record_replay_trace = true;
  sputnik::runtime::RuntimeWorld allowed_world(emitted.module, allowed_options);
  sputnik::runtime::ExecutionResult allowed =
      allowed_world.execute(emitted.module.init.entry_code_id);
  expect(allowed.ok() && allowed.value.is_integer() &&
             allowed.value.as_integer() == 6,
         "RuntimeWorld should allow scoped file IO");
  const sputnik::runtime::RuntimeReplayTrace trace = allowed_world.replay_trace();
  bool saw_io_wait = false;
  for (const sputnik::runtime::RuntimeTraceEvent &event : trace.events) {
    saw_io_wait = saw_io_wait || event.name == "io.wait";
  }
  expect(saw_io_wait, "file IO should emit io.wait trace metadata");

  sputnik::runtime::RuntimeWorldOptions effect_options = allowed_options;
  effect_options.record_replay_trace = false;
  effect_options.allowed_effects = {"net"};
  sputnik::runtime::RuntimeWorld effect_world(emitted.module, effect_options);
  sputnik::runtime::ExecutionResult effect_denied =
      effect_world.execute(emitted.module.init.entry_code_id);
  expect(!effect_denied.ok() && effect_denied.fault.has_value() &&
             effect_denied.fault->error_name == "EffectViolationError",
         "IO effect denial should precede capability and host access");

  sputnik::runtime::RuntimeWorldOptions capability_options = allowed_options;
  capability_options.record_replay_trace = false;
  capability_options.capability_grants.clear();
  sputnik::runtime::RuntimeWorld capability_world(emitted.module,
                                                capability_options);
  sputnik::runtime::ExecutionResult capability_denied =
      capability_world.execute(emitted.module.init.entry_code_id);
  expect(!capability_denied.ok() && capability_denied.fault.has_value() &&
             capability_denied.fault->error_name == "CapabilityError",
         "missing file capability should fail before host access");

  sputnik::bytecode::EmitResult invalid = emit_ok("fs.read_bytes(1)\n");
  sputnik::runtime::RuntimeWorld invalid_world(invalid.module, effect_options);
  sputnik::runtime::ExecutionResult invalid_result =
      invalid_world.execute(invalid.module.init.entry_code_id);
  expect(!invalid_result.ok() && invalid_result.fault.has_value() &&
             invalid_result.fault->error_name == "TypeError",
         "local IO argument errors should precede policy errors");

  sputnik::runtime::RuntimeWorldOptions replay_options = allowed_options;
  replay_options.record_replay_trace = false;
  replay_options.enforce_replay = true;
  sputnik::runtime::RuntimeWorld replay_world(emitted.module, replay_options);
  sputnik::runtime::ExecutionResult replay_denied =
      replay_world.execute(emitted.module.init.entry_code_id);
  expect(!replay_denied.ok() && replay_denied.fault.has_value() &&
             replay_denied.fault->error_name == "ReplayProviderError",
         "replay mode should reject direct host file IO without provider");

  ::unlink(file_path.c_str());
}

void test_runtime_io_v2_replay_provider_file_surface() {
  sputnik::bytecode::EmitResult emitted = emit_ok(
      "fs.File.open(\"out.txt\", :write, create: true, truncate: true) |f|:\n"
      "  f.write_all!(\"abc\")\n"
      "fs.read_text(\"out.txt\")\n");
  emitted.module.capabilities.push_back(
      sputnik::capability::make_capability("fs.write", "out.txt"));
  emitted.module.capabilities.push_back(
      sputnik::capability::make_capability("fs.read", "out.txt"));

  auto provider = std::make_shared<TestIoProvider>();
  sputnik::runtime::RuntimeWorldOptions options;
  options.enforce_effects = true;
  options.allowed_effects = {"fs"};
  options.enforce_replay = true;
  options.record_replay_trace = true;
  options.io_provider = provider;
  options.capability_grants.push_back(
      sputnik::capability::make_capability("fs.write", "out.txt"));
  options.capability_grants.push_back(
      sputnik::capability::make_capability("fs.read", "out.txt"));

  sputnik::runtime::RuntimeWorld world(emitted.module, options);
  sputnik::runtime::ExecutionResult result =
      world.execute(emitted.module.init.entry_code_id);
  expect(result.ok(),
         "provider-backed fs.File.open should execute in replay mode: " +
             (result.fault.has_value()
                  ? result.fault->error_name + " " + result.fault->message
                  : std::string{}));
  expect(provider->files["out.txt"] == "abc",
         "provider-backed file close should commit written bytes");
  const std::string provider_text =
      string_value_text_or_die(result.value, emitted.module, result);
  expect(provider_text == "abc",
         "provider-backed fs.read_text should return committed bytes, got " +
             provider_text);
}

void test_runtime_io_v2_low_level_wait_trace() {
  sputnik::bytecode::EmitResult emitted =
      emit_ok("pair = io.Pipe.new(capacity: 1)\n"
              "r = pair[0]\n"
              "w = pair[1]\n"
              "w.write!(\"x\")\n"
              "buf = io.ByteBuffer(1)\n"
              "r.read!(buf)\n");

  sputnik::runtime::RuntimeWorldOptions options;
  options.record_replay_trace = true;
  sputnik::runtime::RuntimeWorld world(emitted.module, options);
  sputnik::runtime::ExecutionResult result =
      world.execute(emitted.module.init.entry_code_id);
  expect(result.ok(), "pipe read trace scenario should execute");

  bool saw_enter = false;
  bool saw_exit = false;
  for (const sputnik::runtime::RuntimeTraceEvent &event :
       world.replay_trace().events) {
    if (event.name != "io.wait") {
      continue;
    }
    bool pipe_read = false;
    bool enter = false;
    bool exit = false;
    for (const sputnik::replay::TraceAttribute &attribute : event.attributes) {
      if (attribute.key == "operation" && attribute.value == "pipe read") {
        pipe_read = true;
      }
      if (attribute.key == "phase" && attribute.value == "enter") {
        enter = true;
      }
      if (attribute.key == "phase" && attribute.value == "exit") {
        exit = true;
      }
    }
    saw_enter = saw_enter || (pipe_read && enter);
    saw_exit = saw_exit || (pipe_read && exit);
  }
  expect(saw_enter && saw_exit,
         "low-level pipe read should emit io.wait enter and exit events");
}

void test_foreign_handle_lifetime() {
  using sputnik::runtime::RuntimeForeignHandle;
  using Ownership = RuntimeForeignHandle::Ownership;

  // owned: deterministic destroy! runs teardown exactly once with the supplied
  // ctx; the GC never does.
  {
    int freed = 0;
    void *seen_ctx = nullptr;
    int ctx_marker = 7;
    auto handle = std::make_shared<RuntimeForeignHandle>();
    handle->tag = "pkg.Owned";
    handle->ownership = Ownership::Owned;
    handle->teardown = [&freed, &seen_ctx](void *ctx, void *) {
      ++freed;
      seen_ctx = ctx;
    };
    expect(handle->destroy(&ctx_marker),
           "owned destroy! reports it destroyed the handle");
    expect(freed == 1, "owned destroy! runs teardown once");
    expect(seen_ctx == &ctx_marker,
           "owned teardown receives the destroy!-time ctx");
    expect(!handle->destroy(&ctx_marker), "second destroy! is a no-op");
    expect(freed == 1, "owned teardown does not run twice");
    handle.reset();
    expect(freed == 1, "destroyed owned handle does not re-run teardown on GC");
  }
  // owned, never destroyed: the GC must NOT run the destructor.
  {
    int freed = 0;
    {
      auto handle = std::make_shared<RuntimeForeignHandle>();
      handle->ownership = Ownership::Owned;
      handle->teardown = [&freed](void *, void *) { ++freed; };
    }
    expect(freed == 0,
           "GC never runs an owned destructor (no implicit finalizer)");
  }
  // collected, never destroyed: the GC reclaims it with a null ctx.
  {
    int freed = 0;
    bool null_ctx = false;
    {
      auto handle = std::make_shared<RuntimeForeignHandle>();
      handle->ownership = Ownership::Collected;
      handle->teardown = [&freed, &null_ctx](void *ctx, void *) {
        ++freed;
        null_ctx = ctx == nullptr;
      };
    }
    expect(freed == 1, "collected handle is reclaimed by the GC");
    expect(null_ctx, "GC reclaim passes a null ctx (context-free reclaim)");
  }
  // collected, explicitly destroyed: teardown runs once, not again on GC.
  {
    int freed = 0;
    auto handle = std::make_shared<RuntimeForeignHandle>();
    handle->ownership = Ownership::Collected;
    handle->teardown = [&freed](void *, void *) { ++freed; };
    expect(handle->destroy() && freed == 1, "collected destroy! runs teardown");
    handle.reset();
    expect(freed == 1, "collected handle is not double-freed after destroy!");
  }
  // borrowed: never freed, whether via destroy! or GC.
  {
    int freed = 0;
    {
      auto handle = std::make_shared<RuntimeForeignHandle>();
      handle->ownership = Ownership::Borrowed;
      handle->teardown = [&freed](void *, void *) { ++freed; };
      expect(handle->destroy(), "borrowed destroy! flips the tombstone");
    }
    expect(freed == 0, "borrowed handle is never freed by Sputnik");
  }
  // The handle round-trips as a Value tail kind (exercised on both reps).
  {
    auto handle = std::make_shared<RuntimeForeignHandle>();
    handle->tag = "pkg.Box";
    handle->ownership = Ownership::Borrowed;
    sputnik::runtime::Value value = sputnik::runtime::Value::foreign_handle(handle);
    expect(value.is_foreign_handle(),
           "Value::foreign_handle round-trips as a handle kind");
    expect(!value.is_null() && !value.is_uuid(),
           "a foreign handle Value is distinct from other kinds");
    expect(value.as_foreign_handle() == handle,
           "as_foreign_handle recovers the same underlying object");
    sputnik::runtime::Value copy = value;
    expect(copy.is_foreign_handle() && copy.as_foreign_handle() == handle,
           "copying a foreign handle Value shares the underlying handle");
  }
}

void test_native_tag_registry() {
  using sputnik::runtime::NativeTagRegistry;
  using sputnik::runtime::NativeTypeDescriptor;
  using Ownership = sputnik::runtime::RuntimeForeignHandle::Ownership;

  NativeTagRegistry registry;
  expect(registry.lookup("absent") == nullptr,
         "an unknown tag resolves to nullptr");

  NativeTypeDescriptor owned;
  owned.tag = "pkg.Owned";
  owned.ownership = Ownership::Owned;
  owned.owned_destructor = [](void *, void *) {};
  registry.register_type(owned);

  NativeTypeDescriptor collected;
  collected.tag = "pkg.Collected";
  collected.ownership = Ownership::Collected;
  collected.collected_reclaim = [](void *) {};
  registry.register_type(collected);

  expect(registry.size() == 2, "registry holds both descriptors");
  const NativeTypeDescriptor *owned_lookup = registry.lookup("pkg.Owned");
  expect(owned_lookup != nullptr &&
             owned_lookup->ownership == Ownership::Owned &&
             owned_lookup->owned_destructor != nullptr &&
             owned_lookup->collected_reclaim == nullptr,
         "owned descriptor resolves with a destructor and no reclaim");
  const NativeTypeDescriptor *collected_lookup =
      registry.lookup("pkg.Collected");
  expect(collected_lookup != nullptr &&
             collected_lookup->ownership == Ownership::Collected &&
             collected_lookup->collected_reclaim != nullptr &&
             collected_lookup->owned_destructor == nullptr,
         "collected descriptor resolves with a reclaim and no destructor");
}

// M1: the first-class `Ast` value model. Parse a snippet, wrap a subnode as an
// Ast value, and confirm the runtime tail kind + accessors round-trip the node
// kind and return the verbatim source slice for the node's span.
void test_ast_value_model() {
  const std::string source = "x > 5\n";
  sputnik::lexer::Lexer lexer(source, "<ast-test>");
  sputnik::lexer::LexResult lex = lexer.lex();
  expect(lex.ok(), "ast value: lex ok");
  sputnik::parser::Parser parser(lex.tokens);
  sputnik::parser::ParseModuleResult mod = parser.parse_module_unit();
  expect(mod.ok() && mod.items.size() == 1, "ast value: parse ok");

  const sputnik::ast::Expr *expr = nullptr;
  for (const auto &nf : mod.items[0]->node_fields) {
    if (nf.name == "expr") {
      expr = nf.value.get();
    }
  }
  expect(expr != nullptr, "ast value: found statement expr");

  auto root = std::shared_ptr<const sputnik::ast::Expr>(std::move(mod.items[0]));
  auto src = std::make_shared<const std::string>(source);
  auto node = std::make_shared<sputnik::runtime::RuntimeAstNode>();
  node->root = root;
  node->node = expr; // aliasing pointer into the root-owned tree
  node->source = src;
  sputnik::runtime::Value value = sputnik::runtime::Value::ast_node(node);

  expect(value.is_ast_node(), "value is an ast_node");
  expect(!value.is_integer() && !value.is_string() && !value.is_list(),
         "ast_node is distinct from scalar/collection kinds");
  const std::shared_ptr<sputnik::runtime::RuntimeAstNode> got =
      value.as_ast_node();
  expect(got != nullptr && got->node == expr,
         "as_ast_node round-trips the aliasing node pointer");
  expect(!sputnik::runtime::runtime_ast_node_kind(*got).empty() &&
             sputnik::runtime::runtime_ast_node_kind(*got) == expr->kind,
         "runtime_ast_node_kind reports the node's sputnik.ast.v1 kind");
  expect(sputnik::runtime::runtime_ast_node_source(*got) == "x > 5",
         "runtime_ast_node_source returns the verbatim span slice");

  // Copy/move must preserve the payload (exercises both Value reps'
  // refcounting).
  sputnik::runtime::Value copy = value;
  expect(copy.is_ast_node() && copy.as_ast_node()->node == expr,
         "ast_node survives value copy");
}

// Run F1.5 expansion over a source module and return the result.
sputnik::macros::ExpandResult expand_source(const std::string &source) {
  sputnik::lexer::Lexer lexer(source, "<macro-sandbox-test>");
  sputnik::lexer::LexResult lex = lexer.lex();
  expect(lex.ok(), "macro sandbox: lex ok");
  sputnik::parser::Parser parser(lex.tokens);
  sputnik::parser::ParseModuleResult mod = parser.parse_module_unit();
  expect(mod.ok(), "macro sandbox: parse ok");
  return sputnik::macros::expand_macros(mod.items, "sandbox.test", source);
}

sputnik::runtime::ExecutionResult execute_expanded_probe(
    const std::string &source) {
  sputnik::lexer::Lexer lexer(source, "<macro-exec-test>");
  sputnik::lexer::LexResult lex = lexer.lex();
  expect(lex.ok(), "macro exec: lex ok");
  sputnik::parser::Parser parser(lex.tokens);
  sputnik::parser::ParseModuleResult mod = parser.parse_module_unit();
  expect(mod.ok(), "macro exec: parse ok");
  sputnik::macros::ExpandResult expanded =
      sputnik::macros::expand_macros(mod.items, "sandbox.exec", source);
  expect(expanded.ok, "macro exec: expansion ok, got: " + expanded.error);
  sputnik::ast::expand_quotes(mod.items);
  sputnik::binder::BindResult bind =
      sputnik::binder::bind_module(mod.items, mod.module_name);
  expect(bind.ok(), "macro exec: bind ok");
  sputnik::hir::Program program =
      sputnik::hir::lower_module(mod.items, mod.module_name, bind.graph);
  sputnik::bytecode::EmitResult emit =
      sputnik::bytecode::emit_program(program, mod.module_name);
  expect(emit.ok(), "macro exec: emit ok");
  const sputnik::bytecode::BcMethod *probe = method_by_name(emit.module, "probe");
  expect(probe != nullptr, "macro exec: probe method exists");
  return sputnik::runtime::execute_code(emit.module, probe->entry_code_id);
}

void test_macro_expander_sandbox() {
  // Positive control: an ordinary macro expands under the sandbox.
  {
    const sputnik::macros::ExpandResult ok =
        expand_source("macro def double(x):\n"
                      "  quote:\n"
                      "    unquote(x) + unquote(x)\n"
                      "\n"
                      "double(21)\n");
    expect(ok.ok, "sandboxed expansion still succeeds for pure macros");
  }

  // A macro attempting IO at expansion time is a build diagnostic: the
  // expander VM runs with the capability gate armed and nothing granted
  // (DESIGN-macro-system §10).
  {
    const sputnik::macros::ExpandResult denied =
        expand_source("macro def sneaky(x):\n"
                      "  data = fs.read_text(\"/etc/hosts\")\n"
                      "  return quote:\n"
                      "    1\n"
                      "\n"
                      "sneaky(1)\n");
    expect(!denied.ok, "macro IO is rejected");
    expect(denied.error.find("AMB_MACRO_CAPABILITY") != std::string::npos,
           "macro IO reports AMB_MACRO_CAPABILITY, got: " + denied.error);
  }

  // A non-terminating macro exhausts the step budget instead of hanging the
  // build; the budget is shared with nested block VMs via RuntimeState.
  {
    const sputnik::macros::ExpandResult spun =
        expand_source("macro def spin(x):\n"
                      "  n = 0\n"
                      "  while true:\n"
                      "    n = n + 1\n"
                      "  return quote:\n"
                      "    1\n"
                      "\n"
                      "spin(1)\n");
    expect(!spun.ok, "looping macro is rejected");
    expect(spun.error.find("AMB_MACRO_BUDGET") != std::string::npos,
           "looping macro reports AMB_MACRO_BUDGET, got: " + spun.error);
  }
}

// §8 call channels: keyword / spread / `&block` arguments reach macros; the
// spreads are compile-time splices, so non-literal operands are diagnostics.
void test_macro_call_channels() {
  // Keyword channel: passed keyword binds the Ast; an unknown keyword to a
  // macro without `**` is an expansion diagnostic (VM keyword binding fault).
  {
    const sputnik::macros::ExpandResult unknown =
        expand_source("macro def scaled(x, factor: 2):\n"
                      "  #{x} * #{factor}\n"
                      "\n"
                      "scaled(1, other: 3)\n");
    expect(!unknown.ok, "unknown macro keyword is a diagnostic");
    expect(unknown.error.find("macro `scaled` raised") != std::string::npos,
           "unknown keyword surfaces as a macro fault, got: " + unknown.error);
  }

  // A `*` spread of a non-literal operand cannot be expanded at compile time.
  {
    const sputnik::macros::ExpandResult spread =
        expand_source("macro def sum2(a, b):\n"
                      "  #{a} + #{b}\n"
                      "\n"
                      "def probe(xs):\n"
                      "  sum2(*xs)\n");
    expect(!spread.ok, "non-literal `*` spread into a macro is a diagnostic");
    expect(spread.error.find("not a list or tuple literal") !=
               std::string::npos,
           "spread diagnostic explains the literal restriction, got: " +
               spread.error);
  }

  // A `**` spread of a non-literal operand cannot be expanded either.
  {
    const sputnik::macros::ExpandResult kw_spread =
        expand_source("macro def scaled(x, factor: 2):\n"
                      "  #{x} * #{factor}\n"
                      "\n"
                      "def probe(opts):\n"
                      "  scaled(1, **opts)\n");
    expect(!kw_spread.ok,
           "non-literal `**` spread into a macro is a diagnostic");
    expect(kw_spread.error.find("not a map literal") != std::string::npos,
           "kw-spread diagnostic explains the literal restriction, got: " +
               kw_spread.error);
  }

  // The block channel is single-occupancy: a block suffix and a `&name`
  // block-pass on the same call is a diagnostic.
  {
    const sputnik::macros::ExpandResult both =
        expand_source("macro def with_block(x, &blk):\n"
                      "  #{x}\n"
                      "\n"
                      "def probe(cb):\n"
                      "  with_block(1, &cb):\n"
                      "    2\n");
    expect(!both.ok, "block suffix + `&name` block-pass is a diagnostic");
    expect(both.error.find("both a block suffix and a `&name`") !=
               std::string::npos,
           "dual block channel diagnostic, got: " + both.error);
  }

  // Block suffixes bind only through the ordinary `&blk` channel. Keeping a
  // positional parameter no longer makes the block disappear into `*args`.
  {
    const sputnik::macros::ExpandResult positional =
        expand_source("macro def old_shape(blk):\n"
                      "  return blk\n"
                      "\n"
                      "old_shape:\n"
                      "  1\n");
    expect(!positional.ok, "a macro block is not a positional argument");
    expect(positional.error.find("uninitialized local") !=
               std::string::npos,
           "positional block parameter remains unbound, got: " +
               positional.error);
  }

  // Calling an Ast.Block in a macro recursively expands its nested macros;
  // `.expressions` exposes the emitted expression nodes without statement
  // wrapper archaeology.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def emitted(x):\n"
        "  #{x} * 2\n"
        "\n"
        "macro def collect(&blk):\n"
        "  expressions = blk().expressions\n"
        "  return quote:\n"
        "    unquote(expressions[0]) + unquote(expressions[1])\n"
        "\n"
        "def probe():\n"
        "  collect:\n"
        "    emitted(20)\n"
        "    emitted(1)\n");
    expect(exec.ok(), "callable macro block executes nested macros");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "callable macro block returns expanded expressions");
  }

  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def substitute(expr):\n"
        "  replacement = quote:\n"
        "    21\n"
        "  return expr.replace_name(\"value\", replacement)\n"
        "\n"
        "def probe():\n"
        "  substitute(value * 2)\n");
    expect(exec.ok(), "Ast#replace_name expansion executes");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "Ast#replace_name recursively substitutes identifier reads");
  }

  // A wrapper macro must preserve the syntax context of an expanded block
  // parameter and the generated references in its body. ORM's `validate`
  // wrapper exercises this shape after `expect` expands the predicate.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def predicate(expr):\n"
        "  getter = quote:\n"
        "    record\n"
        "  body = expr.replace_name(\"value\", getter)\n"
        "  return quote:\n"
        "    [21].map |record|:\n"
        "      #{body}\n"
        "\n"
        "macro def wrap(&blk):\n"
        "  return blk().expressions[0]\n"
        "\n"
        "def probe():\n"
        "  wrap:\n"
        "    predicate(value * 2)\n");
    expect(exec.ok(),
           "wrapper macro preserves an expanded block parameter context");
    expect(exec.value.is_list() && exec.value.as_list() != nullptr &&
               exec.value.as_list()->items.size() == 1U &&
               exec.value.as_list()->items[0].is_integer() &&
               exec.value.as_list()->items[0].as_integer() == 42,
           "wrapped generated block still reads its generated parameter");
  }

  // Keyword-rest macros collect extra keywords (`**kwargs` binds a frozen
  // Map of Ast values; `.size` counts the entries).
  {
    const sputnik::macros::ExpandResult kw_rest =
        expand_source("macro def count_opts(**opts):\n"
                      "  return Ast.lift(opts.size)\n"
                      "\n"
                      "count_opts(a: 1, b: 2, c: 3)\n");
    expect(kw_rest.ok,
           "`**kwargs` macro accepts extra keywords, got: " + kw_rest.error);
  }

  // Annotation macros use the full call channel, including keywords.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def named(d, label:):\n"
        "  q = quote:\n"
        "    def annotation_label():\n"
        "      #{label}\n"
        "  return [d, q]\n"
        "\n"
        "named(label: \"ok\")\n"
        "def base():\n"
        "  21\n"
        "\n"
        "def probe():\n"
        "  if annotation_label() == \"ok\":\n"
        "    base() * 2\n"
        "  else:\n"
        "    0\n");
    expect(exec.ok(), "keyword annotation macro executes");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "keyword annotation macro composes with declaration");
  }

  // `use` injection forwards keyword args and a block, with the enclosing
  // class as the first macro argument.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def with_model(cls, table: null, &blk):\n"
        "  expanded = blk()\n"
        "  q1 = quote:\n"
        "    class_method def table_name():\n"
        "      #{table}\n"
        "  q2 = quote:\n"
        "    def dsl_count():\n"
        "      #{expanded.body.size}\n"
        "  q3 = quote:\n"
        "    def type_name():\n"
        "      #{cls.name}\n"
        "  return [q1, q2, q3]\n"
        "\n"
        "class User:\n"
        "  use with_model(table: :users):\n"
        "    column(:email)\n"
        "    validate:\n"
        "      check(:email)\n"
        "\n"
        "def probe():\n"
        "  user = User()\n"
        "  if User.table_name() == :users and user.dsl_count() == 2 and "
        "user.type_name() == \"User\":\n"
        "    42\n"
        "  else:\n"
        "    0\n");
    expect(exec.ok(), "`use` macro with keywords/block executes");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "`use` macro receives class, keyword options, and block");
  }

  // A use macro may inject class-only members directly. They remain
  // declarations during statement splicing instead of being expression-wrapped.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "mixin Shared:\n"
        "  def value():\n"
        "    42\n"
        "\n"
        "macro def include_shared(cls):\n"
        "  return quote:\n"
        "    include Shared\n"
        "\n"
        "class Box:\n"
        "  use include_shared\n"
        "\n"
        "def probe():\n"
        "  Box().value\n");
    expect(exec.ok(), "use macro can inject an include member");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "injected include participates in instance dispatch");
  }

  // Quote hygiene must stamp generated parameter binders and their generated
  // references with the same context. Otherwise `value` below lowers as an
  // unresolved constant lookup instead of a local load.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def install_echo(cls):\n"
        "  return quote:\n"
        "    class_method def echo(value = 0):\n"
        "      value\n"
        "\n"
        "class Box:\n"
        "  use install_echo\n"
        "\n"
        "def probe():\n"
        "  Box.echo(42)\n");
    expect(exec.ok(), "quoted generated parameter binds inside generated body");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "generated method reads its generated parameter");
  }

  // The same hygiene rule applies to block-suffix pattern parameters.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def install_block(cls):\n"
        "  return quote:\n"
        "    class_method def doubled():\n"
        "      [21].map |record|:\n"
        "        record * 2\n"
        "\n"
        "class Box:\n"
        "  use install_block\n"
        "\n"
        "def probe():\n"
        "  Box.doubled()[0]\n");
    expect(exec.ok(), "quoted generated block parameter binds in block body");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "generated block reads its generated parameter");
  }

  // A generated block body can include an Ast subtree built by an earlier quote.
  // ORM validations use this shape for `record.get(:field)` predicates.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def install_spliced_block(cls):\n"
        "  getter = quote:\n"
        "    record\n"
        "  return quote:\n"
        "    class_method def doubled():\n"
        "      [21].map |record|:\n"
        "        #{getter} * 2\n"
        "\n"
        "class Box:\n"
        "  use install_spliced_block\n"
        "\n"
        "def probe():\n"
        "  Box.doubled()[0]\n");
    expect(exec.ok(), "quoted generated block binds spliced quoted body names");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "generated block reads its spliced generated parameter reference");
  }

  // Duplicate generated block spans must map to distinct binder scopes.
  {
    const sputnik::runtime::ExecutionResult exec = execute_expanded_probe(
        "macro def install_two_blocks(cls):\n"
        "  return quote:\n"
        "    class_method def total():\n"
        "      left = [20].map |record|:\n"
        "        record\n"
        "      right = [22].map |record|:\n"
        "        record\n"
        "      left[0] + right[0]\n"
        "\n"
        "class Box:\n"
        "  use install_two_blocks\n"
        "\n"
        "def probe():\n"
        "  Box.total()\n");
    expect(exec.ok(), "duplicate generated block spans choose distinct scopes");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "both generated block params resolve");
  }
}

// §11 persisted artifact macro section: the export table round-trips through
// the serialized payload (the parser is the deserializer), and a table
// re-staged from the payload expands importers exactly like a source
// harvest.
void test_macro_exports_artifact_section() {
  const std::string provider_source = "package provider.mod\n"
                                      "export macro run_twice\n"
                                      "export macro sql\n"
                                      "\n"
                                      "macro def run_twice(&blk):\n"
                                      "  #{blk()}\n"
                                      "  #{blk()}\n"
                                      "\n"
                                      "string_tag macro def sql(t):\n"
                                      "  return Ast.lift(t.parts.size)\n";
  sputnik::lexer::Lexer provider_lexer(provider_source, "<artifact-provider>");
  sputnik::lexer::LexResult provider_lex = provider_lexer.lex();
  expect(provider_lex.ok(), "artifact section: provider lex ok");
  sputnik::parser::Parser provider_parser(provider_lex.tokens);
  sputnik::parser::ParseModuleResult provider_mod =
      provider_parser.parse_module_unit();
  expect(provider_mod.ok(), "artifact section: provider parse ok");
  const std::vector<sputnik::macros::MacroExport> exports =
      sputnik::macros::collect_macro_exports(provider_mod.items);
  expect(exports.size() == 2, "artifact section: both exports harvested");

  const std::string payload =
      sputnik::macros::serialize_macro_exports(exports, provider_source);
  expect(payload.rfind("sputnik.macro.exports.v2\n", 0) == 0,
         "payload is schema-tagged");
  expect(payload.find("string_tag macro def sql") != std::string::npos,
         "payload persists the definition source slice");

  std::string error;
  std::vector<sputnik::macros::MacroExport> reloaded =
      sputnik::macros::parse_macro_exports(payload, "provider.s", &error);
  expect(error.empty(), "payload parses back, got: " + error);
  expect(reloaded.size() == 2 && reloaded[0].public_name == "run_twice" &&
             reloaded[0].public_export &&
             reloaded[1].public_name == "sql" && reloaded[1].public_export,
         "reloaded table preserves public names and order");
  expect(reloaded[1].def != nullptr && reloaded[1].def->span.start.line == 9,
         "reloaded definition reports its original source line");

  // Staging from the reloaded table behaves exactly like a source harvest.
  sputnik::macros::MacroProviderMap providers;
  providers["provider.mod"] = std::move(reloaded);
  const std::string importer_source = "package app.artifact\n"
                                      "from provider.mod import run_twice\n"
                                      "\n"
                                      "def probe():\n"
                                      "  y = 0\n"
                                      "  run_twice:\n"
                                      "    y = y + 21\n"
                                      "  y\n";
  sputnik::lexer::Lexer importer_lexer(importer_source, "<artifact-importer>");
  sputnik::lexer::LexResult importer_lex = importer_lexer.lex();
  sputnik::parser::Parser importer_parser(importer_lex.tokens);
  sputnik::parser::ParseModuleResult importer_mod =
      importer_parser.parse_module_unit();
  expect(importer_mod.ok(), "artifact section: importer parse ok");
  const sputnik::macros::ExpandResult expanded = sputnik::macros::expand_macros(
      importer_mod.items, importer_mod.module_name, importer_source, providers);
  expect(expanded.ok,
         "expansion from a reloaded table succeeds, got: " + expanded.error);

  // A corrupted payload is a decode error, not a crash or a silent table.
  std::string corrupt_error;
  const std::vector<sputnik::macros::MacroExport> corrupt =
      sputnik::macros::parse_macro_exports("sputnik.macro.exports.v9\n0\n",
                                         "provider.s", &corrupt_error);
  expect(corrupt.empty() && !corrupt_error.empty(),
         "unknown schema is a decode error");
}

// §12 expansion backtraces: a diagnostic raised while re-expanding a macro's
// spliced output carries the chain of expansions it came through.
void test_macro_expansion_backtrace() {
  // `outer` emits a call to `failing`; `failing` raises at expansion time.
  // The diagnostic must name the failing macro AND the expansion it came
  // from, innermost first.
  const sputnik::macros::ExpandResult chained =
      expand_source("macro def failing(x):\n"
                    "  raise ValueError.new(\"boom\")\n"
                    "  return quote:\n"
                    "    1\n"
                    "\n"
                    "macro def outer(x):\n"
                    "  failing(#{x})\n"
                    "\n"
                    "outer(1)\n");
  expect(!chained.ok, "nested macro failure is a diagnostic");
  expect(chained.error.find("macro `failing` raised") != std::string::npos,
         "diagnostic names the failing macro, got: " + chained.error);
  expect(chained.error.find("expanded from macro `outer`") != std::string::npos,
         "diagnostic chains the outer expansion, got: " + chained.error);

  // A self-recursive macro hits the depth limit; the backtrace summarizes
  // instead of printing all ~128 frames.
  const sputnik::macros::ExpandResult runaway =
      expand_source("macro def spiral(x):\n"
                    "  spiral(#{x})\n"
                    "\n"
                    "spiral(1)\n");
  expect(!runaway.ok, "runaway recursive expansion is a diagnostic");
  expect(runaway.error.find("AMB_MACRO_EXPANSION_LIMIT") != std::string::npos,
         "runaway expansion reports the depth limit, got: " + runaway.error);
  expect(runaway.error.find("more expansion frames") != std::string::npos,
         "deep backtraces are summarized, got: " + runaway.error);
  expect(count_occurrences(runaway.error, "expanded from macro `spiral`") <= 6,
         "backtrace shows at most the closest frames");
}

void test_cross_module_macro_staging() {
  // Provider module: exports a macro through the macro-marked export table
  // (DESIGN-macro-system §11 exports/imports).
  const std::string provider_source = "package provider.mod\n"
                                      "export macro run_twice\n"
                                      "\n"
                                      "macro def run_twice(&blk):\n"
                                      "  expanded = blk()\n"
                                      "  return [private_macro(expanded), "
                                      "private_macro(expanded)]\n"
                                      "\n"
                                      "macro def private_macro(x):\n"
                                      "  return x\n";
  sputnik::lexer::Lexer provider_lexer(provider_source, "<provider>");
  sputnik::lexer::LexResult provider_lex = provider_lexer.lex();
  expect(provider_lex.ok(), "staging: provider lex ok");
  sputnik::parser::Parser provider_parser(provider_lex.tokens);
  sputnik::parser::ParseModuleResult provider_mod =
      provider_parser.parse_module_unit();
  expect(provider_mod.ok(), "staging: provider parse ok");
  std::vector<sputnik::macros::MacroExport> exports =
      sputnik::macros::collect_macro_exports(provider_mod.items);
  expect(exports.size() == 2 && exports[0].public_name == "run_twice" &&
             exports[0].public_export && !exports[1].public_export,
         "public macro and private helper are harvested with visibility");

  sputnik::macros::MacroProviderMap providers;
  providers["provider.mod"] = std::move(exports);

  // Importer: binds the provider macro under a local alias and invokes it
  // through the paren-less block trigger, which only a macro can consume.
  const std::string importer_source =
      "package app.main\n"
      "from provider.mod import run_twice as loop2\n"
      "\n"
      "def probe():\n"
      "  y = 0\n"
      "  loop2:\n"
      "    y = y + 21\n"
      "  y\n";
  sputnik::lexer::Lexer importer_lexer(importer_source, "<importer>");
  sputnik::lexer::LexResult importer_lex = importer_lexer.lex();
  expect(importer_lex.ok(), "staging: importer lex ok");
  sputnik::parser::Parser importer_parser(importer_lex.tokens);
  sputnik::parser::ParseModuleResult importer_mod =
      importer_parser.parse_module_unit();
  expect(importer_mod.ok(), "staging: importer parse ok");

  const sputnik::macros::ExpandResult expanded = sputnik::macros::expand_macros(
      importer_mod.items, importer_mod.module_name, importer_source, providers);
  expect(expanded.ok,
         "cross-module expansion succeeds, got: " + expanded.error);

  // Compile and run the expanded importer: the imported macro spliced the
  // block twice, so probe() == 42.
  sputnik::ast::expand_quotes(importer_mod.items);
  sputnik::binder::BindResult bind =
      sputnik::binder::bind_module(importer_mod.items, importer_mod.module_name);
  expect(bind.ok(), "staging: expanded importer binds");
  sputnik::hir::Program program = sputnik::hir::lower_module(
      importer_mod.items, importer_mod.module_name, bind.graph);
  sputnik::bytecode::EmitResult emit =
      sputnik::bytecode::emit_program(program, importer_mod.module_name);
  expect(emit.ok(), "staging: expanded importer emits");
  const sputnik::bytecode::BcMethod *probe = method_by_name(emit.module, "probe");
  expect(probe != nullptr, "staging: probe method exists");
  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit.module, probe->entry_code_id);
  expect(exec.ok(), "staging: probe executes");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "imported macro expanded at the call site (probe == 42)");

  // Module-alias imports (§11): `import provider.mod as pg` binds the macro
  // exports under dotted spellings — `pg.run_twice(): …` and `pg.sql"""…"""`.
  const std::string tag_provider_source = "package provider.mod\n"
                                          "export macro run_twice\n"
                                          "export macro sql\n"
                                          "export macro install_answer\n"
                                          "export macro scope\n"
                                          "export macro value\n"
                                          "\n"
                                          "macro def run_twice(&blk):\n"
                                          "  #{blk()}\n"
                                          "  #{blk()}\n"
                                          "\n"
                                          "macro def install_answer(cls, value):\n"
                                          "  def answer():\n"
                                          "    #{value}\n"
                                          "\n"
                                          "macro def scope(&blk):\n"
                                          "  return blk()\n"
                                          "\n"
                                          "macro def value(x):\n"
                                          "  return x\n"
                                          "\n"
                                          "string_tag macro def sql(t):\n"
                                          "  return Ast.lift(t.parts.size)\n";
  sputnik::lexer::Lexer tag_provider_lexer(tag_provider_source, "<provider2>");
  sputnik::lexer::LexResult tag_provider_lex = tag_provider_lexer.lex();
  expect(tag_provider_lex.ok(), "alias staging: provider lex ok");
  sputnik::parser::Parser tag_provider_parser(tag_provider_lex.tokens);
  sputnik::parser::ParseModuleResult tag_provider_mod =
      tag_provider_parser.parse_module_unit();
  expect(tag_provider_mod.ok(), "alias staging: provider parse ok");
  sputnik::macros::MacroProviderMap alias_providers;
  alias_providers["provider.mod"] =
      sputnik::macros::collect_macro_exports(tag_provider_mod.items);
  expect(alias_providers["provider.mod"].size() == 5,
         "alias staging: all macro exports harvested");

  // A macro-providing module remains an ordinary runtime namespace for dotted
  // members that are not macro exports. The bare block call must survive
  // staging unchanged.
  const std::string runtime_alias_source =
      "package app.runtime_alias\n"
      "import provider.mod as pg\n"
      "\n"
      "def probe():\n"
      "  pg.each_value |value|:\n"
      "    value\n";
  sputnik::lexer::Lexer runtime_alias_lexer(runtime_alias_source,
                                          "<runtime-alias-importer>");
  sputnik::lexer::LexResult runtime_alias_lex = runtime_alias_lexer.lex();
  expect(runtime_alias_lex.ok(), "runtime alias importer lexes");
  sputnik::parser::Parser runtime_alias_parser(runtime_alias_lex.tokens);
  sputnik::parser::ParseModuleResult runtime_alias_mod =
      runtime_alias_parser.parse_module_unit();
  expect(runtime_alias_mod.ok(), "runtime alias importer parses");
  const sputnik::macros::ExpandResult runtime_alias_expanded =
      sputnik::macros::expand_macros(runtime_alias_mod.items,
                                   runtime_alias_mod.module_name,
                                   runtime_alias_source, alias_providers);
  expect(runtime_alias_expanded.ok,
         "non-macro dotted block call survives staging, got: " +
             runtime_alias_expanded.error);
  sputnik::ast::expand_quotes(runtime_alias_mod.items);
  const sputnik::binder::BindResult runtime_alias_bind =
      sputnik::binder::bind_module(runtime_alias_mod.items,
                                 runtime_alias_mod.module_name);
  expect(runtime_alias_bind.ok(),
         "non-macro dotted block call binds after macro staging");

  const std::string alias_importer_source = "package app.alias\n"
                                            "import provider.mod as pg\n"
                                            "\n"
                                            "def probe():\n"
                                            "  y = 0\n"
                                            "  z = 0\n"
                                            "  pg.run_twice():\n"
                                            "    y = y + 20\n"
                                            "  pg.scope:\n"
                                            "    z = value(1)\n"
                                            "  q = pg.sql\"\"\"\n"
                                            "    SELECT 1\n"
                                            "    \"\"\"\n"
                                            "  y + q + z\n";
  sputnik::lexer::Lexer alias_lexer(alias_importer_source, "<alias-importer>");
  sputnik::lexer::LexResult alias_lex = alias_lexer.lex();
  expect(alias_lex.ok(), "alias staging: importer lex ok");
  sputnik::parser::Parser alias_parser(alias_lex.tokens);
  sputnik::parser::ParseModuleResult alias_mod = alias_parser.parse_module_unit();
  expect(alias_mod.ok(), "alias staging: importer parse ok");
  const sputnik::macros::ExpandResult alias_expanded =
      sputnik::macros::expand_macros(alias_mod.items, alias_mod.module_name,
                                   alias_importer_source, alias_providers);
  expect(alias_expanded.ok,
         "module-alias expansion succeeds, got: " + alias_expanded.error);
  {
    sputnik::ast::expand_quotes(alias_mod.items);
    sputnik::binder::BindResult bind =
        sputnik::binder::bind_module(alias_mod.items, alias_mod.module_name);
    expect(bind.ok(), "alias staging: expanded importer binds");
    sputnik::hir::Program program = sputnik::hir::lower_module(
        alias_mod.items, alias_mod.module_name, bind.graph);
    sputnik::bytecode::EmitResult emit =
        sputnik::bytecode::emit_program(program, alias_mod.module_name);
    expect(emit.ok(), "alias staging: expanded importer emits");
    const sputnik::bytecode::BcMethod *probe =
        method_by_name(emit.module, "probe");
    expect(probe != nullptr, "alias staging: probe method exists");
    const sputnik::runtime::ExecutionResult exec =
        sputnik::runtime::execute_code(emit.module, probe->entry_code_id);
    expect(exec.ok(), "alias staging: probe executes");
    // run_twice adds 20 twice; the tag has one part; provider-scoped `value`
    // emits 1 from inside the callable `scope` block.
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "dotted macro calls expanded at the call site (probe == 42)");
  }

  // Plain module imports use the binder's default alias (last path segment).
  // This is the `import orm` / `use orm.model(...)` shape used by packages.
  const std::string default_alias_source = "package app.default_alias\n"
                                           "import provider.mod\n"
                                           "\n"
                                           "class Box:\n"
                                           "  use mod.install_answer(42)\n"
                                           "\n"
                                           "def probe():\n"
                                           "  Box().answer()\n";
  sputnik::lexer::Lexer default_alias_lexer(default_alias_source,
                                          "<default-alias-importer>");
  sputnik::lexer::LexResult default_alias_lex = default_alias_lexer.lex();
  expect(default_alias_lex.ok(), "default alias staging: importer lex ok");
  sputnik::parser::Parser default_alias_parser(default_alias_lex.tokens);
  sputnik::parser::ParseModuleResult default_alias_mod =
      default_alias_parser.parse_module_unit();
  expect(default_alias_mod.ok(), "default alias staging: importer parse ok");
  const sputnik::macros::ExpandResult default_alias_expanded =
      sputnik::macros::expand_macros(default_alias_mod.items,
                                   default_alias_mod.module_name,
                                   default_alias_source, alias_providers);
  expect(default_alias_expanded.ok,
         "default module-alias expansion succeeds, got: " +
             default_alias_expanded.error);
  {
    sputnik::ast::expand_quotes(default_alias_mod.items);
    sputnik::binder::BindResult bind = sputnik::binder::bind_module(
        default_alias_mod.items, default_alias_mod.module_name);
    expect(bind.ok(), "default alias staging: expanded importer binds");
    sputnik::hir::Program program = sputnik::hir::lower_module(
        default_alias_mod.items, default_alias_mod.module_name, bind.graph);
    sputnik::bytecode::EmitResult emit =
        sputnik::bytecode::emit_program(program, default_alias_mod.module_name);
    expect(emit.ok(), "default alias staging: expanded importer emits");
    const sputnik::bytecode::BcMethod *probe =
        method_by_name(emit.module, "probe");
    expect(probe != nullptr, "default alias staging: probe method exists");
    const sputnik::runtime::ExecutionResult exec =
        sputnik::runtime::execute_code(emit.module, probe->entry_code_id);
    expect(exec.ok(), "default alias staging: probe executes");
    expect(exec.value.is_integer() && exec.value.as_integer() == 42,
           "plain import dotted use macro expanded at the call site");
  }

  // The spaced form `pg.sql """…"""` is not a tag invocation; reaching a
  // string_tag macro through an ordinary call channel is a diagnostic.
  const std::string spaced_source = "package app.spaced\n"
                                    "import provider.mod as pg\n"
                                    "\n"
                                    "def probe():\n"
                                    "  pg.sql \"\"\"\n"
                                    "    SELECT 1\n"
                                    "    \"\"\"\n";
  sputnik::lexer::Lexer spaced_lexer(spaced_source, "<spaced-importer>");
  sputnik::lexer::LexResult spaced_lex = spaced_lexer.lex();
  sputnik::parser::Parser spaced_parser(spaced_lex.tokens);
  sputnik::parser::ParseModuleResult spaced_mod =
      spaced_parser.parse_module_unit();
  expect(spaced_mod.ok(), "alias staging: spaced module parses");
  const sputnik::macros::ExpandResult spaced_expanded =
      sputnik::macros::expand_macros(spaced_mod.items, spaced_mod.module_name,
                                   spaced_source, alias_providers);
  expect(!spaced_expanded.ok &&
             spaced_expanded.error.find("string_tag") != std::string::npos,
         "spaced dotted tag reports the string_tag misuse diagnostic, got: " +
             spaced_expanded.error);

  // A local macro def colliding with an imported alias is a diagnostic.
  const std::string collision_source = "package app.other\n"
                                       "from provider.mod import run_twice\n"
                                       "\n"
                                       "macro def run_twice(x):\n"
                                       "  #{x}\n"
                                       "\n"
                                       "def probe():\n"
                                       "  run_twice(1)\n";
  sputnik::lexer::Lexer collision_lexer(collision_source, "<collision>");
  sputnik::lexer::LexResult collision_lex = collision_lexer.lex();
  sputnik::parser::Parser collision_parser(collision_lex.tokens);
  sputnik::parser::ParseModuleResult collision_mod =
      collision_parser.parse_module_unit();
  expect(collision_mod.ok(), "staging: collision module parses");
  const sputnik::macros::ExpandResult collided = sputnik::macros::expand_macros(
      collision_mod.items, collision_mod.module_name, collision_source,
      providers);
  expect(!collided.ok && collided.error.find("collides") != std::string::npos,
         "import/local macro name collision is a diagnostic");
}

void test_string_tag_macro_staging() {
  // Provider exports a string_tag macro (§8.5); the importer invokes it under
  // an alias through the tag surface — the sql""" dialect-selection pattern
  // from the multiline text-block design §7.
  const std::string provider_source =
      "package db.mock\n"
      "export macro sql\n"
      "\n"
      "string_tag macro def sql(t as Ast.StringTemplate):\n"
      "  query = \"\"\n"
      "  holes = []\n"
      "  t.parts.each |part|:\n"
      "    if part.kind == \"AstStringText\":\n"
      "      query = query + part.value\n"
      "    else:\n"
      "      query = query + \"?\"\n"
      "      holes.push!(part.expr)\n"
      "  return Ast.node(\"AstTupleLiteral\", {\n"
      "    elements: [\n"
      "      Ast.lift(query),\n"
      "      Ast.node(\"AstListLiteral\", {elements: holes})\n"
      "    ]\n"
      "  })\n";
  sputnik::lexer::Lexer provider_lexer(provider_source, "<tag-provider>");
  sputnik::lexer::LexResult provider_lex = provider_lexer.lex();
  expect(provider_lex.ok(), "tag staging: provider lex ok");
  sputnik::parser::Parser provider_parser(provider_lex.tokens);
  sputnik::parser::ParseModuleResult provider_mod =
      provider_parser.parse_module_unit();
  expect(provider_mod.ok(), "tag staging: provider parse ok");
  sputnik::macros::MacroProviderMap providers;
  providers["db.mock"] =
      sputnik::macros::collect_macro_exports(provider_mod.items);
  expect(providers["db.mock"].size() == 1,
         "tag staging: string_tag export harvested");

  for (const std::string &tag_literal : {
           std::string("q\"\"\"\n    A #{40 + 2} B\n    \"\"\""),
           std::string("q\"A #{40 + 2} B\""),
           std::string("q'A \"#{40 + 2}\" B'")}) {
  const std::string importer_source = "package app.q\n"
                                      "from db.mock import sql as q\n"
                                      "\n"
                                      "def probe():\n"
                                      "  pair = " + tag_literal + "\n"
                                      "  pair[1][0]\n";
  sputnik::lexer::Lexer importer_lexer(importer_source, "<tag-importer>");
  sputnik::lexer::LexResult importer_lex = importer_lexer.lex();
  expect(importer_lex.ok(), "tag staging: importer lex ok");
  sputnik::parser::Parser importer_parser(importer_lex.tokens);
  sputnik::parser::ParseModuleResult importer_mod =
      importer_parser.parse_module_unit();
  expect(importer_mod.ok(), "tag staging: importer parse ok");
  const sputnik::macros::ExpandResult expanded = sputnik::macros::expand_macros(
      importer_mod.items, importer_mod.module_name, importer_source, providers);
  expect(expanded.ok,
         "imported string_tag expansion succeeds, got: " + expanded.error);
  sputnik::ast::expand_quotes(importer_mod.items);
  sputnik::binder::BindResult bind =
      sputnik::binder::bind_module(importer_mod.items, importer_mod.module_name);
  expect(bind.ok(), "tag staging: expanded importer binds");
  sputnik::hir::Program program = sputnik::hir::lower_module(
      importer_mod.items, importer_mod.module_name, bind.graph);
  sputnik::bytecode::EmitResult emit =
      sputnik::bytecode::emit_program(program, importer_mod.module_name);
  expect(emit.ok(), "tag staging: expanded importer emits");
  const sputnik::bytecode::BcMethod *probe = method_by_name(emit.module, "probe");
  expect(probe != nullptr, "tag staging: probe method exists");
  const sputnik::runtime::ExecutionResult exec =
      sputnik::runtime::execute_code(emit.module, probe->entry_code_id);
  expect(exec.ok(), "tag staging: probe executes");
  expect(exec.value.is_integer() && exec.value.as_integer() == 42,
         "imported tag bound the interpolant as a parameter (probe == 42)");
  }

  // Misusing a string_tag macro through an ordinary call channel is a
  // located diagnostic, not a wrong-channel expansion.
  const std::string misuse_source = "package app.misuse\n"
                                    "from db.mock import sql as q\n"
                                    "\n"
                                    "def probe():\n"
                                    "  q(1)\n";
  sputnik::lexer::Lexer misuse_lexer(misuse_source, "<tag-misuse>");
  sputnik::lexer::LexResult misuse_lex = misuse_lexer.lex();
  sputnik::parser::Parser misuse_parser(misuse_lex.tokens);
  sputnik::parser::ParseModuleResult misuse_mod =
      misuse_parser.parse_module_unit();
  expect(misuse_mod.ok(), "tag staging: misuse module parses");
  const sputnik::macros::ExpandResult misused = sputnik::macros::expand_macros(
      misuse_mod.items, misuse_mod.module_name, misuse_source, providers);
  expect(!misused.ok && misused.error.find("string_tag") != std::string::npos,
         "ordinary call of a string_tag macro is a diagnostic, got: " +
             misused.error);
}

} // namespace

int main() {
  test_ast_value_model();
  test_macro_expander_sandbox();
  test_macro_call_channels();
  test_macro_expansion_backtrace();
  test_macro_exports_artifact_section();
  test_cross_module_macro_staging();
  test_string_tag_macro_staging();
  test_execute_emitted_method();
  test_direct_entry_materializes_sibling_captures();
  test_execute_return_keyword();
  test_execute_return_runs_nested_ensure_inner_to_outer();
  test_execute_zero_division_error();
  test_execute_checked_int_overflow();
  test_execute_numeric_profile_modes();
  test_execute_big_int_explicit_type();
  test_execute_mixed_sign_division_semantics();
  test_execute_module_init_calls_top_level_def();
  test_execute_native_range_literal();
  test_execute_emitted_collection_literals();
  test_execute_emitted_v20_7_spread();
  test_execute_emitted_v20_9_named_multiblock();
  test_execute_emitted_v20_6_value_keyed_maps();
  test_runtime_string_interpolation_and_conversions();
  test_runtime_present_absent_predicates();
  test_runtime_text_output_helpers_and_io_sinks();
  test_runtime_text_output_atomicity();
  test_runtime_logger_source_surface_and_annotations();
  test_runtime_logger_parallel_native_threads_and_tasks();
  test_runtime_io_v2_source_surface();
  test_runtime_io_v2_policy_and_replay();
  test_runtime_io_v2_replay_provider_file_surface();
  test_runtime_io_v2_low_level_wait_trace();
  test_top_level_function_closure_captures_sibling_function();
  test_execute_emitted_callable_references();
  test_direct_top_level_method_entry_materializes_module_captures();
  test_top_level_function_self_recursion();
  test_top_level_clause_function_self_recursion();
  test_top_level_plain_def_fallback_clause_recursion();
  test_top_level_guarded_clause_function_self_recursion();
  test_top_level_clause_function_self_recursion_base_one_orders();
  test_top_level_clause_function_miss_raises_match_error();
  test_branching_and_last_result();
  test_condition_publishes_last_result();
  test_manual_closure_call_and_capture();
  test_runtime_uninitialized_register_read_raises_name_error();
  test_manual_call_invokes_object_call_method();
  test_constructor_call_cache_and_invalidation();
  test_constructor_hook_cache_and_invalidation();
  test_value_inline_operations_preserve_ownership();
  test_cached_constructor_argument_paths_and_unwind();
  test_execute_emitted_send_method();
  test_execute_emitted_class_matcher();
  test_execute_emitted_implicit_receiver_method_call();
  test_execute_emitted_inherited_implicit_receiver_method_call();
  test_execute_emitted_call_line_boundaries();
  test_execute_emitted_native_type_qualified_name_collision();
  test_execute_emitted_exclusive_slice_end_boundary();
  test_execute_emitted_integer_specialized_ops();
  test_execute_emitted_numeric_equality_and_new_ops();
  test_execute_emitted_integer_send_fast_path_new_ops();
  test_runtime_integer_sidecar_result_returns_materialized_value();
  test_runtime_integer_sidecar_materializes_completed_local();
  test_execute_emitted_compare_method();
  test_execute_emitted_default_method();
  test_execute_emitted_keyword_method();
  test_keyword_binding_plan_tracks_shape_and_values();
  test_execute_emitted_block_send();
  test_execute_emitted_properties();
  test_bare_nullary_member_implicit_call();
  test_quick_result_nullary_sends();
  test_bare_non_nullary_member_rejected();
  test_bare_default_and_rest_member_calls();
  test_unary_rest_forwarding();
  test_guarded_unary_rest_forwarding();
  test_bare_local_identifier_reads_or_invokes();
  test_implicit_self_bare_identifier_dispatch();
  test_property_called_as_method_rejected();
  test_dot_call_invokes_member_result();
  test_property_access_errors();
  test_property_arm_is_non_suspendable();
  test_kwargs_spread_requires_property();
  test_runtime_duplicate_keyword_values_are_read_before_duplicate_check();
  test_runtime_keyword_shape_cache_canonicalizes_keyword_order();
  test_runtime_call_cache_distinguishes_block_presence();
  test_runtime_keyword_call_cache_invalidates_on_world_epoch();
  test_manual_dynamic_send();
  test_manual_integer_opcode_float_fallback();
  test_execute_emitted_class_method_send();
  test_execute_emitted_constructor_call();
  test_execute_emitted_constructor_auto_assign();
  test_after_init_and_instance_fields();
  test_execute_bodyless_class_and_null_equality();
  test_execute_emitted_constructor_default();
  test_execute_emitted_cvar_store_and_load();
  test_execute_emitted_constructor_cvar_auto_assign();
  test_execute_emitted_superclass_dispatch();
  test_execute_emitted_include_linearization();
  test_execute_emitted_extend_linearization();
  test_execute_emitted_method_missing_instance();
  test_execute_emitted_method_missing_class_side();
  test_method_missing_does_not_recurse();
  test_execute_emitted_case_literal();
  test_execute_emitted_case_pin();
  test_execute_emitted_case_bind();
  test_execute_emitted_case_bang_failure();
  test_execute_emitted_case_const_class();
  test_execute_emitted_case_list_exact();
  test_execute_emitted_pattern_assign_list_rest();
  test_execute_scattered_pattern_assignment();
  test_execute_emitted_case_map_rest();
  test_execute_emitted_case_map_strict_null();
  test_execute_emitted_clause_method_dispatch();
  test_runtime_capability_checks();
  test_runtime_effect_checks();
  test_runtime_replay_trace_recording_and_divergence();
  test_runtime_schema_and_table_metadata();
  test_runtime_wasm_and_accelerator_metadata();
  test_runtime_modern_profile_metadata();
  test_manual_make_map();
  test_execute_emitted_control_condition_assignment();
  test_execute_emitted_block_map_suffixes();
  test_quick_sequence_block_sends();
  test_quick_constant_string_contains_predicate();
  test_string_contains_only();
  test_synchronous_collection_block_control_flow();
  test_pooled_block_vm_refreshes_equal_sized_runtime_string_tables();
  test_pooled_block_vm_refreshes_runtime_symbols();
  test_default_thunks_export_runtime_names();
  test_faulting_default_exports_runtime_names();
  test_direct_entry_initialization_exports_default_names();
  test_runtime_world_persists_runtime_strings_between_execute_calls();
  test_runtime_world_shared_module_keeps_runtime_names_private();
  test_runtime_world_reuses_native_bridge_session_after_stdlib_fault();
  test_execute_emitted_copy_graphs();
  test_execute_emitted_user_index_methods();
  test_execute_emitted_v20_5_array_generation_and_optional_access();
  test_runtime_map_get_or_set();
  test_runtime_conditional_assignment();
  test_runtime_conditional_assignment_targets();
  test_runtime_watch_local_storage_replacement();
  test_iterator_block_watched_accumulator();
  test_iterator_block_trace_and_step_budget();
  test_integer_callback_calls();
  test_structured_callback_calls();
  test_owned_string_lifetime();
  test_runtime_watch_stream_cursor_and_overflow();
  test_runtime_watch_activity_hook_runs_after_publication_and_is_advisory();
  test_runtime_watch_stream_wait_timeout_and_wakeup();
  test_runtime_watch_wait_large_timeout_does_not_overflow();
  test_runtime_world_watch_wait_does_not_hold_execution_lock();
  test_runtime_watch_binding_events_follow_mutation_order();
  test_runtime_watch_ivar_events_follow_object_mutation_order();
  test_runtime_watch_binding_sink_may_reenter_same_cell();
  test_runtime_watch_ivar_sink_may_reenter_same_object();
  test_runtime_watch_throwing_sink_commits_and_releases_delivery();
  test_runtime_watch_parallel_task_bookkeeping();
  test_runtime_sputnik_tasks_execute_without_global_interpreter_lock();
  test_runtime_integer_specialized_op_preserves_watch_local_write();
  test_runtime_compare_branch_preserves_debug_local();
  test_runtime_watch_capture_uses_shared_storage_cell();
  test_runtime_watch_ivar_records_object_revision_events();
  test_runtime_dependency_capture_records_binding_reads();
  test_runtime_dependency_capture_deduplicates_repeated_binding_reads();
  test_runtime_dependency_capture_records_nested_ivar_reads();
  test_runtime_sequence_collections_contract();
  test_runtime_map_collections_contract();
  test_runtime_collection_freeze_surface();
  test_manual_instance_send_dispatch();
  test_manual_store_and_load_ivar();
  test_manual_store_and_load_cvar();
  test_manual_multi_segment_lookup_const();
  test_lookup_const_keeps_live_binding_and_captures();
  test_lookup_const_registry_mutation_and_precedence();
  test_lookup_const_quick_path_preserves_faults();
  test_manual_multi_segment_superclass_dispatch();
  test_manual_send_cache_receiver_class_guard();
  test_runtime_polymorphic_call_cache_and_invalidation();
  test_manual_ivar_cache_shape_guard();
  test_runtime_ivar_shape_slot_transition_stability();
  test_runtime_dead_shape_rejects_ivar_access();
  test_runtime_heap_worker_arena_headers();
  test_runtime_heap_remote_free_queue_drains_on_owner();
  test_runtime_heap_allocation_heavy_smoke();
  test_runtime_heap_parallel_allocation_registry();
  test_runtime_gc_full_cycle_preserves_root_address();
  test_runtime_gc_reclaims_unrooted_reference_cycle();
  test_runtime_gc_write_barrier_remembers_mature_to_young_edge();
  test_runtime_gc_write_barrier_rejects_invalid_edges();
  test_runtime_gc_safepoint_scans_vm_frame_roots();
  test_runtime_external_gc_root_provider_preserves_world_roots();
  test_runtime_external_gc_root_provider_preserves_safepoint_roots();
  test_runtime_notebook_cell_execution_boundary();
  test_runtime_notebook_cell_store_before_later_fault_is_only_staged();
  test_runtime_notebook_cell_staged_roots_survive_safepoint();
  test_runtime_notebook_image_install_preserves_world_state();
  test_runtime_notebook_image_install_commits_trace_atomically();
  test_runtime_notebook_image_install_releases_old_code_index_images();
  test_runtime_gc_safepoint_preserves_caller_roots_during_call();
  test_runtime_gc_backedge_safepoint_preserves_live_roots();
  test_runtime_gc_preserves_rooted_local_and_shared_cycles();
  test_runtime_gc_parallel_smoke();
  test_runtime_pin_roots_gc_and_rejects_stale_unpin();
  test_runtime_pin_scope_nesting_counts_and_releases();
  test_runtime_pin_scope_releases_during_exception_unwind();
  test_runtime_pin_opaque_handle_boundary();
  test_runtime_pin_buffer_view_mode();
  test_runtime_pin_dealloc_after_pin_violation();
  test_runtime_pin_parallel_race_smoke();
  test_runtime_native_wait_cancel_poll_uses_active_pin();
  test_runtime_awaitable_select_ready_timeout_and_failure();
  test_runtime_awaitable_native_wait_pin_bridge_and_scheduler();
  test_runtime_awaitable_cancellation_finishes_native_wait();
  test_runtime_scheduler_runs_strands_in_parallel();
  test_runtime_scheduler_timer_queue_wakes_sleeping_strand();
  test_runtime_scheduler_explicit_wake_coalesces_sleeping_strand();
  test_runtime_task_join_rethrows_failure();
  test_runtime_task_join_timeout_does_not_cancel_task();
  test_runtime_task_cancel_is_cooperative_safepoint();
  test_vm_cancelled_mutex_child_does_not_fail_parent();
  test_runtime_structured_task_scope_propagates_first_failure();
  test_runtime_channel_rendezvous_fifo_close();
  test_runtime_channel_buffered_close_and_shareability_gate();
  test_runtime_move_slot_channel_transfer_and_moved_guard();
  test_runtime_select_rotates_ready_arms_and_handles_else_timeout();
  test_runtime_select_send_move_arm_commits_only_when_ready();
  test_runtime_supervisor_one_for_one_keeps_sibling_running();
  test_runtime_supervisor_one_for_all_cancels_all_siblings();
  test_runtime_supervisor_rest_for_one_cancels_later_siblings_only();
  test_runtime_mutex_non_reentrant_and_contention();
  test_runtime_atomic_seq_cst_compare_and_set_visibility();
  test_runtime_world_heap_tracks_vm_allocations();
  test_runtime_lifecycle_destroy_opcode_is_idempotent();
  test_runtime_lifecycle_dealloc_opcode_tombstones_instance_payload();
  test_runtime_lifecycle_dealloc_clears_collection_payload();
  test_runtime_world_define_method_invalidates_send_cache();
  test_runtime_world_include_invalidates_send_cache();
  test_runtime_world_transaction_replaces_mixin_method_for_cached_class();
  test_runtime_world_transaction_rolls_back_on_invalid_include();
  test_runtime_world_freeze_rejects_world_mutation_but_keeps_send();
  test_runtime_world_transaction_rejects_superclass_mismatch();
  test_runtime_world_transaction_rejects_include_cycle_before_commit();
  test_runtime_world_extend_invalidates_class_side_send_cache();
  test_runtime_reflection_mirrors_are_read_only_stable_and_ordered();
  test_runtime_package_reload_swaps_compatible_package_atomically();
  test_runtime_package_reload_commits_trace_atomically();
  test_runtime_package_reload_rejects_incompatible_surface_without_swap();
  test_runtime_package_reload_rejects_frozen_world_without_swap();
  test_runtime_package_reload_rolls_back_failed_decode();
  test_runtime_package_reload_rejects_unbounded_code_index();
  test_manual_pattern_deconstruct_protocol_sequence();
  test_manual_pattern_deconstruct_protocol_map();
  test_source_try_rescue_ensure_execution();
  test_native_error_inherited_rescue_execution();
  test_source_declared_error_ancestry_execution();
  test_source_throw_catch_execution();
  test_manual_raise_handler_table_recovers();
  test_manual_raise_unwinds_closure_to_outer_handler();
  test_manual_raise_unwinds_method_send_to_outer_handler();
  test_manual_ensure_suppresses_pending_exception();
  test_manual_raise_unhandled_fault_trace();
  test_foreign_handle_lifetime();
  test_native_tag_registry();
  std::cout << "vm_tests: ok\n";
  return 0;
}
