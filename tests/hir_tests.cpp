#include "frontend/binder/binder.h"
#include "frontend/hir/hir.h"
#include "frontend/lexer/lexer.h"
#include "frontend/parser/parser.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

sputnik::hir::Program lower_ok(const std::string &source,
                             std::string module_name = "") {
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

  module_name = parse_result.module_name;
  return sputnik::hir::lower_module(parse_result.items, parse_result.module_name,
                                  bind_result.graph);
}

sputnik::hir::Program lower_expanded_ok(const std::string &source) {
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

  sputnik::ast::expand_quotes(parse_result.items);
  sputnik::binder::BindResult bind_result =
      sputnik::binder::bind_module(parse_result.items, parse_result.module_name);
  if (!bind_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(bind_result.diagnostics);
    std::exit(1);
  }
  return sputnik::hir::lower_module(parse_result.items, parse_result.module_name,
                                  bind_result.graph);
}

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "hir test failed: " << message << "\n";
    std::exit(1);
  }
}

const sputnik::hir::Procedure *
procedure_by_name(const sputnik::hir::Program &program, const std::string &name) {
  for (const sputnik::hir::Procedure &procedure : program.procedures) {
    if (procedure.name == name) {
      return &procedure;
    }
  }
  return nullptr;
}

const sputnik::hir::Procedure *procedure_by_id(const sputnik::hir::Program &program,
                                             const std::string &id) {
  for (const sputnik::hir::Procedure &procedure : program.procedures) {
    if (procedure.id == id) {
      return &procedure;
    }
  }
  return nullptr;
}

const sputnik::ast::Expr *list_item(const sputnik::ast::Expr &expr,
                                  const std::string &field_name,
                                  std::size_t index) {
  for (const sputnik::ast::ListField &field : expr.list_fields) {
    if (field.name == field_name) {
      return index < field.values.size() ? field.values[index].get() : nullptr;
    }
  }
  return nullptr;
}

const sputnik::ast::Expr *node_field(const sputnik::ast::Expr &expr,
                                   const std::string &field_name) {
  for (const sputnik::ast::NodeField &field : expr.node_fields) {
    if (field.name == field_name) {
      return field.value.get();
    }
  }
  return nullptr;
}

const sputnik::ast::Expr *module_item_by_name(const sputnik::hir::Program &program,
                                            const std::string &name) {
  if (program.root == nullptr) {
    return nullptr;
  }
  for (const sputnik::ast::ListField &field : program.root->list_fields) {
    if (field.name != "items") {
      continue;
    }
    for (const std::unique_ptr<sputnik::ast::Expr> &item : field.values) {
      if (item == nullptr) {
        continue;
      }
      for (const sputnik::ast::StringField &string_field : item->string_fields) {
        if (string_field.name == "name" && string_field.value == name) {
          return item.get();
        }
      }
    }
  }
  return nullptr;
}

std::string string_field(const sputnik::ast::Expr &expr,
                         const std::string &name) {
  for (const sputnik::ast::StringField &field : expr.string_fields) {
    if (field.name == name) {
      return field.value;
    }
  }
  return "";
}

bool bool_field(const sputnik::ast::Expr &expr, const std::string &name) {
  for (const sputnik::ast::BoolField &field : expr.bool_fields) {
    if (field.name == name) {
      return field.value;
    }
  }
  return false;
}

bool contains_kind(const sputnik::ast::Expr &expr, const std::string &kind) {
  if (expr.kind == kind) {
    return true;
  }
  for (const sputnik::ast::NodeField &field : expr.node_fields) {
    if (field.value != nullptr && contains_kind(*field.value, kind)) {
      return true;
    }
  }
  for (const sputnik::ast::ListField &field : expr.list_fields) {
    for (const std::unique_ptr<sputnik::ast::Expr> &value : field.values) {
      if (value != nullptr && contains_kind(*value, kind)) {
        return true;
      }
    }
  }
  return false;
}

const sputnik::ast::Expr *find_kind_with_bool(const sputnik::ast::Expr &expr,
                                            const std::string &kind,
                                            const std::string &field_name) {
  if (expr.kind == kind && bool_field(expr, field_name)) {
    return &expr;
  }
  for (const sputnik::ast::NodeField &field : expr.node_fields) {
    if (field.value != nullptr) {
      if (const sputnik::ast::Expr *found =
              find_kind_with_bool(*field.value, kind, field_name)) {
        return found;
      }
    }
  }
  for (const sputnik::ast::ListField &field : expr.list_fields) {
    for (const std::unique_ptr<sputnik::ast::Expr> &value : field.values) {
      if (value != nullptr) {
        if (const sputnik::ast::Expr *found =
                find_kind_with_bool(*value, kind, field_name)) {
          return found;
        }
      }
    }
  }
  return nullptr;
}

void test_method_and_send_lowering() {
  const sputnik::hir::Program program =
      lower_ok("def normalize(numbers):\n"
               "  numbers.map: _1.email.downcase() .uniq()\n");
  expect(program.root != nullptr && program.root->kind == "HModule",
         "module root exists");
  const sputnik::hir::Procedure *normalize =
      procedure_by_name(program, "normalize");
  expect(normalize != nullptr, "normalize procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*normalize->body, "items", 0);
  expect(stmt != nullptr && stmt->kind == "HLastSet",
         "statement wrapped in HLastSet");
  const sputnik::ast::Expr *expr = nullptr;
  for (const sputnik::ast::NodeField &field : stmt->node_fields) {
    if (field.name == "expr") {
      expr = field.value.get();
    }
  }
  expect(expr != nullptr && expr->kind == "HSend",
         "outer chain lowers to HSend");
  expect(string_field(*expr, "selector") == "uniq", "outer selector");
}

void test_module_def_materializes_callable_binding() {
  const sputnik::hir::Program program = lower_ok("def f(x):\n"
                                               "  x + 42\n"
                                               "\n"
                                               "f(3)\n");
  const sputnik::hir::Procedure *init =
      procedure_by_name(program, "__module_init__");
  expect(init != nullptr && init->body != nullptr, "module init exists");

  const sputnik::ast::Expr *method = module_item_by_name(program, "f");
  expect(method != nullptr && method->kind == "HMethod", "method item exists");
  const std::string method_procedure = string_field(*method, "procedure");

  // Module function slots are pre-declared to null before any closure is built
  // (so a def can forward-reference a later def without reading an
  // uninitialized capture), then assigned their real closure. Find the store
  // that carries the closure, and the final statement, rather than assuming a
  // fixed index.
  const sputnik::ast::Expr *store = nullptr;
  const sputnik::ast::Expr *closure = nullptr;
  const sputnik::ast::Expr *call_stmt = nullptr;
  for (int i = 0;; ++i) {
    const sputnik::ast::Expr *item = list_item(*init->body, "items", i);
    if (item == nullptr) {
      break;
    }
    call_stmt = item;
    if (store == nullptr && item->kind == "HStoreLocal") {
      const sputnik::ast::Expr *expr = node_field(*item, "expr");
      if (expr != nullptr && expr->kind == "HClosure") {
        store = item;
        closure = expr;
      }
    }
  }
  expect(store != nullptr && store->kind == "HStoreLocal",
         "module def initializes function binding");
  expect(closure != nullptr && closure->kind == "HClosure",
         "module def stores callable closure");
  expect(string_field(*closure, "procedure") == method_procedure,
         "module def closure points at method body");

  expect(call_stmt != nullptr && call_stmt->kind == "HLastSet",
         "module call remains after def initialization");
  const sputnik::ast::Expr *call_expr = node_field(*call_stmt, "expr");
  expect(call_expr != nullptr && call_expr->kind == "HCall",
         "top-level call stays callable invocation");
  const sputnik::ast::Expr *callable = node_field(*call_expr, "callable");
  expect(callable != nullptr && callable->kind == "HLoadLocal",
         "top-level call reads initialized function binding");
  expect(string_field(*callable, "slot") == string_field(*store, "slot"),
         "top-level call uses same function slot");
}

void test_module_def_closure_captures_prior_function() {
  const sputnik::hir::Program program = lower_ok("def tap(x):\n"
                                               "  x\n"
                                               "\n"
                                               "def describe(a):\n"
                                               "  tap(a)\n"
                                               "\n"
                                               "describe(7)\n");
  const sputnik::hir::Procedure *init =
      procedure_by_name(program, "__module_init__");
  expect(init != nullptr && init->body != nullptr, "module init exists");

  // Slots are pre-nulled first, then each def's real closure is stored; find
  // the closure that captures `tap` (`describe`) rather than a fixed index.
  const sputnik::ast::Expr *describe_store = nullptr;
  const sputnik::ast::Expr *describe_closure = nullptr;
  for (int i = 0;; ++i) {
    const sputnik::ast::Expr *item = list_item(*init->body, "items", i);
    if (item == nullptr) {
      break;
    }
    if (item->kind != "HStoreLocal") {
      continue;
    }
    const sputnik::ast::Expr *expr = node_field(*item, "expr");
    if (expr != nullptr && expr->kind == "HClosure" &&
        list_item(*expr, "captures", 0) != nullptr) {
      describe_store = item;
      describe_closure = expr;
      break;
    }
  }
  expect(describe_store != nullptr && describe_store->kind == "HStoreLocal",
         "second module def initializes function binding");
  expect(describe_closure != nullptr && describe_closure->kind == "HClosure",
         "second module def stores callable closure");
  const sputnik::ast::Expr *capture = list_item(*describe_closure, "captures", 0);
  expect(capture != nullptr && capture->kind == "HCapture",
         "second module closure captures first function");
  expect(string_field(*capture, "source_slot") == "l0",
         "second module closure captures tap slot");

  const sputnik::hir::Procedure *describe =
      procedure_by_id(program, string_field(*describe_closure, "procedure"));
  expect(describe != nullptr, "describe procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*describe->body, "items", 0);
  const sputnik::ast::Expr *call =
      stmt == nullptr ? nullptr : node_field(*stmt, "expr");
  expect(call != nullptr && call->kind == "HCall", "describe body calls tap");
  const sputnik::ast::Expr *callable = node_field(*call, "callable");
  expect(callable != nullptr && callable->kind == "HLoadCapture",
         "describe body reads captured tap");
}

void test_module_def_closure_captures_self() {
  const sputnik::hir::Program program = lower_ok("def f(x):\n"
                                               "  f(x)\n"
                                               "\n"
                                               "f(1)\n");
  const sputnik::hir::Procedure *init =
      procedure_by_name(program, "__module_init__");
  expect(init != nullptr && init->body != nullptr, "module init exists");

  // Skip the pre-null slot seeds; find the store that carries the closure.
  const sputnik::ast::Expr *store = nullptr;
  const sputnik::ast::Expr *closure = nullptr;
  for (int i = 0;; ++i) {
    const sputnik::ast::Expr *item = list_item(*init->body, "items", i);
    if (item == nullptr) {
      break;
    }
    if (item->kind != "HStoreLocal") {
      continue;
    }
    const sputnik::ast::Expr *expr = node_field(*item, "expr");
    if (expr != nullptr && expr->kind == "HClosure") {
      store = item;
      closure = expr;
      break;
    }
  }
  expect(closure != nullptr && closure->kind == "HClosure",
         "recursive def stores closure");
  const sputnik::ast::Expr *capture = list_item(*closure, "captures", 0);
  expect(capture != nullptr && capture->kind == "HCapture",
         "recursive def captures itself");
  expect(string_field(*capture, "source_slot") == string_field(*store, "slot"),
         "self capture reads the function slot");

  const sputnik::hir::Procedure *function =
      procedure_by_id(program, string_field(*closure, "procedure"));
  expect(function != nullptr && function->captures.size() == 1,
         "recursive procedure has capture metadata");
  expect(contains_kind(*function->body, "HLoadCapture"),
         "recursive body reads self capture");
}

void test_module_clause_def_materializes_callable_binding() {
  const sputnik::hir::Program program =
      lower_ok("def fact(0): 1\n"
               "def fact(n) if n > 0: n * fact(n - 1)\n"
               "\n"
               "fact(3)\n");
  const sputnik::hir::Procedure *init =
      procedure_by_name(program, "__module_init__");
  expect(init != nullptr && init->body != nullptr, "module init exists");

  // Skip the pre-null slot seeds; find the closure store and the last statement.
  const sputnik::ast::Expr *store = nullptr;
  const sputnik::ast::Expr *closure = nullptr;
  const sputnik::ast::Expr *call_stmt = nullptr;
  for (int i = 0;; ++i) {
    const sputnik::ast::Expr *item = list_item(*init->body, "items", i);
    if (item == nullptr) {
      break;
    }
    call_stmt = item;
    if (store == nullptr && item->kind == "HStoreLocal") {
      const sputnik::ast::Expr *expr = node_field(*item, "expr");
      if (expr != nullptr && expr->kind == "HClosure") {
        store = item;
        closure = expr;
      }
    }
  }
  expect(store != nullptr && store->kind == "HStoreLocal",
         "module clause def initializes function binding");
  expect(closure != nullptr && closure->kind == "HClosure",
         "module clause def stores callable closure");
  const sputnik::ast::Expr *capture = list_item(*closure, "captures", 0);
  expect(capture != nullptr && string_field(*capture, "source_kind") == "local",
         "module clause closure captures itself from local slot");
  expect(string_field(*capture, "source_slot") == string_field(*store, "slot"),
         "module clause self capture uses function slot");

  expect(call_stmt != nullptr && call_stmt->kind == "HLastSet",
         "module clause call remains after initialization");
  const sputnik::hir::Procedure *function =
      procedure_by_id(program, string_field(*closure, "procedure"));
  expect(function != nullptr && function->captures.size() == 1,
         "module clause procedure has capture metadata");
  const sputnik::ast::Expr *method = module_item_by_name(program, "fact");
  expect(method != nullptr && contains_kind(*method, "HLoadCapture"),
         "module clause body reads recursive capture");
}

void test_safe_navigation_lowering() {
  const sputnik::hir::Program program = lower_ok("def city(user):\n"
                                               "  user.?.address.?.city\n");
  const sputnik::hir::Procedure *city = procedure_by_name(program, "city");
  expect(city != nullptr, "city procedure exists");
  expect(city->locals.size() == 3, "safe-nav creates temp locals");
  expect(city->locals[1].role == "temp", "first safe-nav temp role");
  expect(city->locals[2].role == "temp", "second safe-nav temp role");
  const sputnik::ast::Expr *stmt = list_item(*city->body, "items", 0);
  expect(stmt != nullptr && stmt->kind == "HLastSet", "safe-nav stmt wrapped");
  const sputnik::ast::Expr *expr = node_field(*stmt, "expr");
  expect(expr != nullptr && expr->kind == "HIf",
         "safe-nav lowers to explicit HIf");
  expect(contains_kind(*expr, "HIsNull"), "safe-nav uses HIsNull guard");
  expect(!contains_kind(*expr, "HSafeSend"),
         "HSafeSend removed from final HIR");

  const sputnik::ast::Expr *cond = node_field(*expr, "cond");
  expect(cond != nullptr && cond->kind == "HIsNull", "outer safe cond");
  const sputnik::ast::Expr *stored = node_field(*cond, "expr");
  expect(stored != nullptr && stored->kind == "HStoreLocal",
         "outer guard stores receiver once");
  expect(string_field(*stored, "slot") == "l2", "outer temp slot");

  const sputnik::ast::Expr *inner = node_field(*stored, "expr");
  expect(inner != nullptr && inner->kind == "HIf",
         "nested safe stage preserved");
}

void test_safe_call_and_index_lowering() {
  const sputnik::hir::Program program = lower_ok("def probe(fn, xs):\n"
                                               "  fn.?.(1)\n"
                                               "  xs.?.[0]\n");
  const sputnik::hir::Procedure *probe = procedure_by_name(program, "probe");
  expect(probe != nullptr, "probe procedure exists");
  expect(probe->locals.size() == 4, "safe call/index create temp locals");

  const sputnik::ast::Expr *call_stmt = list_item(*probe->body, "items", 0);
  expect(call_stmt != nullptr, "safe call stmt exists");
  const sputnik::ast::Expr *call_expr = node_field(*call_stmt, "expr");
  expect(call_expr != nullptr && call_expr->kind == "HIf",
         "safe call lowers to HIf");
  expect(contains_kind(*call_expr, "HCall"), "safe call keeps ordinary HCall");
  expect(!contains_kind(*call_expr, "HSafeCall"),
         "HSafeCall removed from final HIR");

  const sputnik::ast::Expr *index_stmt = list_item(*probe->body, "items", 1);
  expect(index_stmt != nullptr, "safe index stmt exists");
  const sputnik::ast::Expr *index_expr = node_field(*index_stmt, "expr");
  expect(index_expr != nullptr && index_expr->kind == "HIf",
         "safe index lowers to HIf");
  expect(contains_kind(*index_expr, "HIndex"),
         "safe index keeps ordinary HIndex");
  expect(!contains_kind(*index_expr, "HSafeIndex"),
         "HSafeIndex removed from final HIR");
}

void test_optional_index_lowering() {
  const sputnik::hir::Program program = lower_ok("def probe(xs, i):\n"
                                               "  xs[?i]\n");
  const sputnik::hir::Procedure *probe = procedure_by_name(program, "probe");
  expect(probe != nullptr, "optional index procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*probe->body, "items", 0);
  expect(stmt != nullptr, "optional index stmt exists");
  const sputnik::ast::Expr *expr = node_field(*stmt, "expr");
  expect(expr != nullptr && expr->kind == "HIndex",
         "optional bracket lowers to HIndex");
  expect(bool_field(*expr, "optional"), "optional HIndex marker");
}

void test_builtin_send_lowering() {
  const sputnik::hir::Program program =
      lower_ok("def invoke(recv, selector, value):\n"
               "  send(recv, \"touch\")\n"
               "  send(recv, selector, value, urgent: true)\n");
  const sputnik::hir::Procedure *invoke = procedure_by_name(program, "invoke");
  expect(invoke != nullptr, "invoke procedure exists");

  const sputnik::ast::Expr *static_stmt = list_item(*invoke->body, "items", 0);
  expect(static_stmt != nullptr, "static send stmt exists");
  const sputnik::ast::Expr *static_expr = node_field(*static_stmt, "expr");
  expect(static_expr != nullptr && static_expr->kind == "HSend",
         "static builtin send lowers to HSend");
  expect(string_field(*static_expr, "selector") == "touch",
         "static send selector unquoted");

  const sputnik::ast::Expr *dynamic_stmt = list_item(*invoke->body, "items", 1);
  expect(dynamic_stmt != nullptr, "dynamic send stmt exists");
  const sputnik::ast::Expr *dynamic_expr = node_field(*dynamic_stmt, "expr");
  expect(dynamic_expr != nullptr && dynamic_expr->kind == "HSendDyn",
         "dynamic builtin send lowers to HSendDyn");
  const sputnik::ast::Expr *selector_expr =
      node_field(*dynamic_expr, "selector_expr");
  expect(selector_expr != nullptr && selector_expr->kind == "HCall" &&
             bool_field(*selector_expr, "bare_identifier"),
         "dynamic selector retains ordinary identifier evaluation");
  expect(list_item(*dynamic_expr, "pos_args", 0) != nullptr,
         "dynamic send forwards extra positional args");
  const sputnik::ast::Expr *kw = list_item(*dynamic_expr, "kw_args", 0);
  expect(kw != nullptr && kw->kind == "HKeywordArg",
         "dynamic send forwards keyword args");
}

void test_kernel_watch_lowering() {
  const sputnik::hir::Program local_program = lower_ok("x = 1\n"
                                                     "Kernel.watch(x)\n");
  const sputnik::hir::Procedure *local_init =
      procedure_by_name(local_program, "__module_init__");
  expect(local_init != nullptr && local_init->body != nullptr,
         "watch local init exists");
  expect(contains_kind(*local_init->body, "HWatchLocal"),
         "Kernel.watch(local) lowers to HWatchLocal");
  expect(!contains_kind(*local_init->body, "HWatchUnsupported"),
         "Kernel.watch(local) is supported");

  const sputnik::hir::Program capture_program =
      lower_ok("def watch_each(xs, x):\n"
               "  xs.map: Kernel.watch(x)\n");
  bool saw_capture_watch = false;
  for (const sputnik::hir::Procedure &procedure : capture_program.procedures) {
    saw_capture_watch =
        saw_capture_watch || (procedure.body != nullptr &&
                              contains_kind(*procedure.body, "HWatchCapture"));
  }
  expect(saw_capture_watch, "Kernel.watch(capture) lowers to HWatchCapture");

  const sputnik::hir::Program ivar_program =
      lower_ok("class Particle:\n"
               "  def observe():\n"
               "    Kernel.watch(@mass)\n");
  bool saw_ivar_watch = false;
  for (const sputnik::hir::Procedure &procedure : ivar_program.procedures) {
    saw_ivar_watch =
        saw_ivar_watch || (procedure.body != nullptr &&
                           contains_kind(*procedure.body, "HWatchIvar"));
  }
  expect(saw_ivar_watch, "Kernel.watch(ivar) lowers to HWatchIvar");

  const sputnik::hir::Program shadowed_program = lower_ok("Kernel = 1\n"
                                                        "x = 2\n"
                                                        "Kernel.watch(x)\n");
  const sputnik::hir::Procedure *shadowed_init =
      procedure_by_name(shadowed_program, "__module_init__");
  expect(shadowed_init != nullptr && shadowed_init->body != nullptr,
         "shadowed Kernel init exists");
  expect(!contains_kind(*shadowed_init->body, "HWatchLocal"),
         "shadowed Kernel.watch remains ordinary send");
  expect(contains_kind(*shadowed_init->body, "HSend"),
         "shadowed Kernel.watch keeps HSend");
}

void test_collection_literal_lowering() {
  const sputnik::hir::Program program = lower_ok("[1, 2]\n"
                                               "(3, 4)\n"
                                               "{5}\n"
                                               "{id: :ok}\n");
  const sputnik::hir::Procedure *init =
      procedure_by_name(program, "__module_init__");
  expect(init != nullptr && init->body != nullptr, "module init exists");

  const sputnik::ast::Expr *list_stmt = list_item(*init->body, "items", 0);
  const sputnik::ast::Expr *tuple_stmt = list_item(*init->body, "items", 1);
  const sputnik::ast::Expr *set_stmt = list_item(*init->body, "items", 2);
  const sputnik::ast::Expr *map_stmt = list_item(*init->body, "items", 3);
  expect(list_stmt != nullptr && tuple_stmt != nullptr && set_stmt != nullptr &&
             map_stmt != nullptr,
         "collection literal statements exist");

  const sputnik::ast::Expr *list_expr = node_field(*list_stmt, "expr");
  const sputnik::ast::Expr *tuple_expr = node_field(*tuple_stmt, "expr");
  const sputnik::ast::Expr *set_expr = node_field(*set_stmt, "expr");
  const sputnik::ast::Expr *map_expr = node_field(*map_stmt, "expr");
  expect(list_expr != nullptr && list_expr->kind == "HListLiteral",
         "list literal lowers to HListLiteral");
  expect(tuple_expr != nullptr && tuple_expr->kind == "HTupleLiteral",
         "tuple literal lowers to HTupleLiteral");
  expect(set_expr != nullptr && set_expr->kind == "HSetLiteral",
         "set literal lowers to HSetLiteral");
  expect(map_expr != nullptr && map_expr->kind == "HMapLiteral",
         "map literal lowers to HMapLiteral");
  expect(contains_kind(*map_expr, "HMapEntry"), "map entry is preserved");
  expect(contains_kind(*map_expr, "HConst"), "symbol value lowers to HConst");
}

void test_inline_conditional_and_conditional_literal_lowering() {
  const sputnik::hir::Program program = lower_ok("if true then 1 else 2\n"
                                               "[1, 2 if true]\n"
                                               "{id: 1 unless false}\n");
  const sputnik::hir::Procedure *init =
      procedure_by_name(program, "__module_init__");
  expect(init != nullptr && init->body != nullptr, "module init exists");

  const sputnik::ast::Expr *inline_stmt = list_item(*init->body, "items", 0);
  const sputnik::ast::Expr *list_stmt = list_item(*init->body, "items", 1);
  const sputnik::ast::Expr *map_stmt = list_item(*init->body, "items", 2);
  expect(inline_stmt != nullptr && list_stmt != nullptr && map_stmt != nullptr,
         "conditional lowering statements exist");

  const sputnik::ast::Expr *inline_expr = node_field(*inline_stmt, "expr");
  expect(inline_expr != nullptr && inline_expr->kind == "HIf",
         "inline conditional lowers to HIf");

  const sputnik::ast::Expr *list_expr = node_field(*list_stmt, "expr");
  expect(list_expr != nullptr && list_expr->kind == "HListLiteral",
         "conditional list remains HListLiteral");
  const sputnik::ast::Expr *conditional_element =
      list_item(*list_expr, "elements", 1);
  expect(conditional_element != nullptr &&
             conditional_element->kind == "HConditionalElement",
         "conditional list element lowers");
  expect(string_field(*conditional_element, "condition_kind") == "if",
         "conditional list kind preserved");

  const sputnik::ast::Expr *map_expr = node_field(*map_stmt, "expr");
  expect(map_expr != nullptr && map_expr->kind == "HMapLiteral",
         "conditional map remains HMapLiteral");
  const sputnik::ast::Expr *entry = list_item(*map_expr, "entries", 0);
  expect(entry != nullptr && entry->kind == "HMapEntry",
         "conditional map entry lowers");
  expect(string_field(*entry, "condition_kind") == "unless",
         "conditional map kind preserved");
  expect(node_field(*entry, "condition") != nullptr,
         "conditional map condition lowers");
}

void test_conditional_chain_lowering() {
  const auto program = lower_ok(
      "def pipeline(items, enabled):\n"
      "  items .map if enabled |x|: x + 1 .first()\n");
  const auto *proc = procedure_by_name(program, "pipeline");
  expect(proc != nullptr && proc->body != nullptr, "pipeline procedure exists");
  const auto *stmt = list_item(*proc->body, "items", 0);
  const auto *send = node_field(*stmt, "expr");
  expect(send != nullptr && send->kind == "HSend" &&
             string_field(*send, "selector") == "first",
         "continuation is outside the guard");
  const auto *let = node_field(*send, "receiver");
  expect(let != nullptr && let->kind == "HLet", "receiver is bound before guard");
  const auto *binding = node_field(*let, "binding");
  expect(binding != nullptr && binding->kind == "HStoreLocal" &&
             node_field(*binding, "expr")->kind == "HCall" &&
             bool_field(*node_field(*binding, "expr"), "bare_identifier"),
         "receiver binding evaluates original receiver once");
  const auto *branch = node_field(*let, "body");
  expect(branch != nullptr && branch->kind == "HIf", "guard uses ordinary HIf");
  const auto *applied = node_field(*list_item(*node_field(*branch, "then_body"), "items", 0), "expr");
  const auto *skipped = node_field(*list_item(*node_field(*branch, "else_body"), "items", 0), "expr");
  expect(applied->kind == "HSend" && string_field(*applied, "selector") == "map" &&
             contains_kind(*applied, "HClosure"), "call and closure stay in taken branch");
  expect(skipped->kind == "HLoadLocal" &&
             string_field(*skipped, "slot") == string_field(*binding, "slot") &&
             string_field(*node_field(*applied, "receiver"), "slot") == string_field(*binding, "slot"),
         "both branches share the exact saved receiver");
  expect(!contains_kind(*proc->body, "HUnsupported"), "guard fully lowers");
}

void test_string_interpolation_lowering() {
  const sputnik::hir::Program program = lower_ok("def describe(name):\n"
                                               "  \"hello #{name}\"\n");
  const sputnik::hir::Procedure *describe =
      procedure_by_name(program, "describe");
  expect(describe != nullptr, "describe procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*describe->body, "items", 0);
  expect(stmt != nullptr && stmt->kind == "HLastSet",
         "string interpolation statement exists");
  const sputnik::ast::Expr *expr = node_field(*stmt, "expr");
  expect(expr != nullptr && expr->kind == "HStringBuild",
         "interpolation lowers to HStringBuild");
  const sputnik::ast::Expr *first = list_item(*expr, "parts", 0);
  const sputnik::ast::Expr *second = list_item(*expr, "parts", 1);
  expect(first != nullptr && first->kind == "HConstStr",
         "literal part lowers to HConstStr");
  expect(string_field(*first, "value") == "hello ", "literal text preserved");
  expect(second != nullptr && second->kind == "HStringify",
         "expression part lowers to HStringify");
  expect(string_field(*second, "mode") == "display", "stringify mode");
  const sputnik::ast::Expr *inner = node_field(*second, "expr");
  expect(inner != nullptr && inner->kind == "HCall" && bool_field(*inner, "bare_identifier"),
         "stringify wraps lowered expression");
}

void test_shadowed_send_stays_call() {
  const sputnik::hir::Program program =
      lower_ok("def invoke(send, recv, selector):\n"
               "  send(recv, selector)\n");
  const sputnik::hir::Procedure *invoke = procedure_by_name(program, "invoke");
  expect(invoke != nullptr, "shadowed invoke procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*invoke->body, "items", 0);
  expect(stmt != nullptr, "shadowed send stmt exists");
  const sputnik::ast::Expr *expr = node_field(*stmt, "expr");
  expect(expr != nullptr && expr->kind == "HCall",
         "shadowed send remains HCall");
  expect(!contains_kind(*expr, "HSendDyn"),
         "shadowed send does not lower to HSendDyn");
}

void test_w13_operator_lowering() {
  const sputnik::hir::Program program = lower_ok("def ops(x, xs, a, b):\n"
                                               "  x in xs\n"
                                               "  a and b\n"
                                               "  a or b\n"
                                               "  1..10\n"
                                               "  1...10\n"
                                               "  1..10:2\n"
                                               "  a ?? b\n");
  const sputnik::hir::Procedure *ops = procedure_by_name(program, "ops");
  expect(ops != nullptr, "ops procedure exists");

  const sputnik::ast::Expr *in_stmt = list_item(*ops->body, "items", 0);
  const sputnik::ast::Expr *in_expr =
      in_stmt == nullptr ? nullptr : node_field(*in_stmt, "expr");
  expect(in_expr != nullptr && in_expr->kind == "HSend", "in lowers to send");
  expect(string_field(*in_expr, "selector") == "contains?",
         "in selector is contains?");
  expect(node_field(*in_expr, "receiver") != nullptr &&
             bool_field(*node_field(*in_expr, "receiver"), "bare_identifier"),
         "in receiver is rhs collection");

  const sputnik::ast::Expr *and_stmt = list_item(*ops->body, "items", 1);
  const sputnik::ast::Expr *and_expr =
      and_stmt == nullptr ? nullptr : node_field(*and_stmt, "expr");
  expect(and_expr != nullptr && and_expr->kind == "HLogical",
         "and lowers to HLogical");
  expect(string_field(*and_expr, "op") == "and", "and op preserved");

  const sputnik::ast::Expr *or_stmt = list_item(*ops->body, "items", 2);
  const sputnik::ast::Expr *or_expr =
      or_stmt == nullptr ? nullptr : node_field(*or_stmt, "expr");
  expect(or_expr != nullptr && or_expr->kind == "HLogical",
         "or lowers to HLogical");
  expect(string_field(*or_expr, "op") == "or", "or op preserved");
  const auto *coalesce_stmt = list_item(*ops->body, "items", 6);
  const auto *coalesce = node_field(*coalesce_stmt, "expr");
  expect(coalesce != nullptr && coalesce->kind == "HLogical" &&
             string_field(*coalesce, "op") == "??",
         "coalescing lowers to a lazy primitive rather than a method send");

  const sputnik::ast::Expr *range_stmt = list_item(*ops->body, "items", 3);
  const sputnik::ast::Expr *range_expr =
      range_stmt == nullptr ? nullptr : node_field(*range_stmt, "expr");
  expect(range_expr != nullptr && range_expr->kind == "HSend",
         "range lowers to constructor send");
  expect(string_field(*range_expr, "selector") == "new",
         "range constructor selector");
  const sputnik::ast::Expr *receiver = node_field(*range_expr, "receiver");
  expect(receiver != nullptr && receiver->kind == "HLoadConst",
         "range receiver is Range constant");
  expect(string_field(*receiver, "path") == "Range", "range constant path");
  const sputnik::ast::Expr *inclusive = list_item(*range_expr, "kw_args", 0);
  expect(inclusive != nullptr && inclusive->kind == "HKeywordArg",
         "range carries inclusive_end kwarg");
  expect(string_field(*inclusive, "name") == "inclusive_end",
         "range kwarg name");

  const sputnik::ast::Expr *exclusive_stmt = list_item(*ops->body, "items", 4);
  const sputnik::ast::Expr *exclusive_expr =
      exclusive_stmt == nullptr ? nullptr : node_field(*exclusive_stmt, "expr");
  expect(exclusive_expr != nullptr && exclusive_expr->kind == "HSend",
         "exclusive range lowers to constructor send");
  const sputnik::ast::Expr *exclusive_inclusive =
      list_item(*exclusive_expr, "kw_args", 0);
  expect(exclusive_inclusive != nullptr &&
             node_field(*exclusive_inclusive, "value") != nullptr &&
             string_field(*node_field(*exclusive_inclusive, "value"),
                          "token") == "KEYWORD_FALSE",
         "exclusive range lowers inclusive_end false");

  const sputnik::ast::Expr *stepped_stmt = list_item(*ops->body, "items", 5);
  const sputnik::ast::Expr *stepped_expr =
      stepped_stmt == nullptr ? nullptr : node_field(*stepped_stmt, "expr");
  const sputnik::ast::Expr *step_kwarg =
      stepped_expr == nullptr ? nullptr : list_item(*stepped_expr, "kw_args", 1);
  expect(step_kwarg != nullptr && string_field(*step_kwarg, "name") == "step",
         "stepped range lowers step kwarg");
}

void test_compare_chain_lowering() {
  const sputnik::hir::Program program = lower_ok("def bounds(a, x, b):\n"
                                               "  a < x <= b\n"
                                               "  a > x >= b\n");
  const sputnik::hir::Procedure *bounds = procedure_by_name(program, "bounds");
  expect(bounds != nullptr, "bounds procedure exists");

  const sputnik::ast::Expr *ascending_stmt =
      list_item(*bounds->body, "items", 0);
  const sputnik::ast::Expr *ascending =
      ascending_stmt == nullptr ? nullptr : node_field(*ascending_stmt, "expr");
  expect(ascending != nullptr && ascending->kind == "HCompareChain",
         "ascending chain lowers to HCompareChain");
  expect(node_field(*ascending, "first") != nullptr &&
             bool_field(*node_field(*ascending, "first"), "bare_identifier"),
         "ascending first operand lowers");
  const sputnik::ast::Expr *ascending_first_link =
      list_item(*ascending, "links", 0);
  const sputnik::ast::Expr *ascending_second_link =
      list_item(*ascending, "links", 1);
  expect(ascending_first_link != nullptr &&
             string_field(*ascending_first_link, "op") == "<",
         "ascending first link op");
  expect(ascending_second_link != nullptr &&
             string_field(*ascending_second_link, "op") == "<=",
         "ascending second link op");

  const sputnik::ast::Expr *descending_stmt =
      list_item(*bounds->body, "items", 1);
  const sputnik::ast::Expr *descending =
      descending_stmt == nullptr ? nullptr : node_field(*descending_stmt, "expr");
  expect(descending != nullptr && descending->kind == "HCompareChain",
         "descending chain lowers to HCompareChain");
  const sputnik::ast::Expr *descending_first_link =
      list_item(*descending, "links", 0);
  const sputnik::ast::Expr *descending_second_link =
      list_item(*descending, "links", 1);
  expect(descending_first_link != nullptr &&
             string_field(*descending_first_link, "op") == ">",
         "descending first link op");
  expect(descending_second_link != nullptr &&
             string_field(*descending_second_link, "op") == ">=",
         "descending second link op");
}

void test_clause_method_lowering() {
  const sputnik::hir::Program program = lower_ok("def area(shape):\n"
                                               "  when Point(x, y):\n"
                                               "    x * y\n"
                                               "  when Rect(w:, h:):\n"
                                               "    w * h\n"
                                               "  else:\n"
                                               "    shape\n"
                                               "\n"
                                               "def fact(0): 1\n"
                                               "def fact(n) if n > 0: n\n");

  const sputnik::ast::Expr *area = module_item_by_name(program, "area");
  expect(area != nullptr && area->kind == "HMethod", "area HMethod exists");
  const sputnik::ast::Expr *area_clause0 = list_item(*area, "clauses", 0);
  const sputnik::ast::Expr *area_clause1 = list_item(*area, "clauses", 1);
  expect(area_clause0 != nullptr && area_clause0->kind == "HClause",
         "first area clause lowered");
  expect(area_clause1 != nullptr && area_clause1->kind == "HClause",
         "second area clause lowered");
  expect(string_field(*area_clause0, "subject_kind") == "single_positional",
         "single positional clause kind");
  const sputnik::ast::Expr *area_pattern0 = node_field(*area_clause0, "pattern");
  const sputnik::ast::Expr *area_pattern1 = node_field(*area_clause1, "pattern");
  const sputnik::ast::Expr *area_compiled0 =
      node_field(*area_clause0, "compiled_pattern");
  const sputnik::ast::Expr *area_compiled1 =
      node_field(*area_clause1, "compiled_pattern");
  expect(area_pattern0 != nullptr && area_pattern0->kind == "PatHead",
         "head pattern lowered structurally");
  expect(area_pattern1 != nullptr && area_pattern1->kind == "PatHead",
         "keyword head pattern lowered structurally");
  expect(area_compiled0 != nullptr &&
             area_compiled0->kind == "HCompiledPattern",
         "first compiled pattern exists");
  expect(area_compiled1 != nullptr &&
             area_compiled1->kind == "HCompiledPattern",
         "second compiled pattern exists");
  const sputnik::ast::Expr *area_compiled0_ir =
      node_field(*area_compiled0, "pattern_ir");
  const sputnik::ast::Expr *area_compiled1_ir =
      node_field(*area_compiled1, "pattern_ir");
  expect(area_compiled0_ir != nullptr && area_compiled0_ir->kind == "PIrHead",
         "first compiled pattern IR");
  expect(area_compiled1_ir != nullptr && area_compiled1_ir->kind == "PIrHead",
         "second compiled pattern IR");
  expect(string_field(*area_compiled0_ir, "destructure_mode") == "POSITIONAL",
         "first head IR positional mode");
  expect(bool_field(*area_compiled0_ir, "requires_deconstruct"),
         "first head IR requires deconstruct");
  expect(!bool_field(*area_compiled0_ir, "requires_deconstruct_keys"),
         "first head IR does not require deconstruct_keys");
  expect(string_field(*area_compiled1_ir, "destructure_mode") == "KEYS",
         "second head IR keys mode");
  expect(!bool_field(*area_compiled1_ir, "requires_deconstruct"),
         "second head IR does not require deconstruct");
  expect(bool_field(*area_compiled1_ir, "requires_deconstruct_keys"),
         "second head IR requires deconstruct_keys");
  expect(!bool_field(*area_compiled1_ir, "needs_full_map"),
         "second head IR does not require full map");
  expect(list_item(*area_compiled1_ir, "requested_keys", 0) != nullptr &&
             string_field(*list_item(*area_compiled1_ir, "requested_keys", 0),
                          "name") == "w",
         "second head IR first requested key");
  expect(list_item(*area_compiled1_ir, "requested_keys", 1) != nullptr &&
             string_field(*list_item(*area_compiled1_ir, "requested_keys", 1),
                          "name") == "h",
         "second head IR second requested key");
  expect(string_field(*area_pattern0, "head") == "Point", "first head name");
  expect(string_field(*area_pattern1, "head") == "Rect", "second head name");
  expect(list_item(*area_pattern0, "pos_args", 0) != nullptr &&
             list_item(*area_pattern0, "pos_args", 0)->kind == "PatBind" &&
             string_field(*list_item(*area_pattern0, "pos_args", 0), "name") ==
                 "x",
         "first head positional bind");
  expect(list_item(*area_pattern1, "kw_fields", 0) != nullptr &&
             string_field(*list_item(*area_pattern1, "kw_fields", 0), "name") ==
                 "w",
         "first keyword field name");
  expect(node_field(*area, "else_body") != nullptr, "area else body lowered");

  const sputnik::hir::Procedure *area_proc = procedure_by_name(program, "area");
  expect(area_proc != nullptr, "area procedure exists");
  expect(area_proc->locals.size() >= 5, "area locals include pattern bindings");
  expect(area_proc->locals[0].name == "shape", "area param local");
  expect(area_proc->locals[1].name == "x" &&
             area_proc->locals[1].role == "pattern",
         "area x pattern local");
  expect(area_proc->locals[2].name == "y" &&
             area_proc->locals[2].role == "pattern",
         "area y pattern local");

  const sputnik::ast::Expr *area_body = node_field(*area_clause0, "body");
  expect(area_body != nullptr, "area clause body exists");
  const sputnik::ast::Expr *area_stmt = list_item(*area_body, "items", 0);
  expect(area_stmt != nullptr, "area clause stmt exists");
  const sputnik::ast::Expr *area_expr = node_field(*area_stmt, "expr");
  expect(area_expr != nullptr && area_expr->kind == "HSend",
         "area clause expr lowered");
  const sputnik::ast::Expr *area_recv = node_field(*area_expr, "receiver");
  const sputnik::ast::Expr *area_arg = list_item(*area_expr, "pos_args", 0);
  expect(area_recv != nullptr && bool_field(*area_recv, "bare_identifier"),
         "pattern receiver lowers to local");
  expect(area_arg != nullptr && bool_field(*area_arg, "bare_identifier"),
         "pattern arg lowers to local");

  const sputnik::ast::Expr *fact = module_item_by_name(program, "fact");
  expect(fact != nullptr && fact->kind == "HMethod", "fact HMethod exists");
  expect(list_item(*fact, "clauses", 1) != nullptr, "fact clauses merged");
  const sputnik::ast::Expr *fact_clause1 = list_item(*fact, "clauses", 1);
  expect(fact_clause1 != nullptr, "fact second clause exists");
  const sputnik::ast::Expr *fact_guard = node_field(*fact_clause1, "guard");
  expect(fact_guard != nullptr && contains_kind(*fact_guard, "HLoadLocal"),
         "fact guard uses local pattern binding");
}

void test_case_pattern_lowering() {
  const sputnik::hir::Program program = lower_ok("def choose(x):\n"
                                               "  case! x:\n"
                                               "    when 0:\n"
                                               "      1\n"
                                               "    when n if n > 0:\n"
                                               "      n\n"
                                               "    else:\n"
                                               "      -1\n");
  const sputnik::hir::Procedure *choose = procedure_by_name(program, "choose");
  expect(choose != nullptr, "choose procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*choose->body, "items", 0);
  expect(stmt != nullptr, "case stmt exists");
  const sputnik::ast::Expr *dispatch = node_field(*stmt, "expr");
  expect(dispatch != nullptr && dispatch->kind == "HMatchDispatch",
         "case lowers to HMatchDispatch");

  const sputnik::ast::Expr *arm0 = list_item(*dispatch, "arms", 0);
  const sputnik::ast::Expr *arm1 = list_item(*dispatch, "arms", 1);
  expect(arm0 != nullptr && arm1 != nullptr, "case arms exist");
  const sputnik::ast::Expr *pattern0 = node_field(*arm0, "pattern");
  const sputnik::ast::Expr *pattern1 = node_field(*arm1, "pattern");
  const sputnik::ast::Expr *compiled0 = node_field(*arm0, "compiled_pattern");
  const sputnik::ast::Expr *compiled1 = node_field(*arm1, "compiled_pattern");
  expect(pattern0 != nullptr && pattern0->kind == "PatLiteral",
         "literal case pattern lowered structurally");
  expect(string_field(*pattern0, "value") == "0", "literal pattern value");
  expect(pattern1 != nullptr && pattern1->kind == "PatBind",
         "bind case pattern lowered structurally");
  expect(string_field(*pattern1, "name") == "n", "bind pattern name");
  expect(compiled0 != nullptr && compiled0->kind == "HCompiledPattern",
         "first case compiled pattern exists");
  expect(compiled1 != nullptr && compiled1->kind == "HCompiledPattern",
         "second case compiled pattern exists");
  expect(node_field(*compiled0, "pattern_ir") != nullptr &&
             node_field(*compiled0, "pattern_ir")->kind == "PIrLiteral",
         "literal case compiled pattern IR");
  expect(node_field(*compiled1, "pattern_ir") != nullptr &&
             node_field(*compiled1, "pattern_ir")->kind == "PIrBind",
         "bind case compiled pattern IR");
  expect(
      node_field(*compiled0, "match_program") != nullptr &&
          node_field(*node_field(*compiled0, "match_program"), "root") !=
              nullptr &&
          node_field(*node_field(*compiled0, "match_program"), "root")->kind ==
              "PLiteral",
      "literal case match program");

  const sputnik::ast::Expr *guard = node_field(*arm1, "guard");
  expect(guard != nullptr && contains_kind(*guard, "HLoadLocal"),
         "case guard uses pattern local");
  const sputnik::ast::Expr *body = node_field(*arm1, "body");
  expect(body != nullptr, "case body exists");
  const sputnik::ast::Expr *body_stmt = list_item(*body, "items", 0);
  const sputnik::ast::Expr *body_expr =
      body_stmt == nullptr ? nullptr : node_field(*body_stmt, "expr");
  expect(body_expr != nullptr && bool_field(*body_expr, "bare_identifier"),
         "case body uses pattern local");
}

void test_case_matcher_expr_lowering() {
  const sputnik::hir::Program program = lower_ok("def choose(x, limit):\n"
                                               "  case x:\n"
                                               "    when limit + 1:\n"
                                               "      x\n"
                                               "    else:\n"
                                               "      0\n");
  const sputnik::hir::Procedure *choose = procedure_by_name(program, "choose");
  expect(choose != nullptr, "matcher choose procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*choose->body, "items", 0);
  expect(stmt != nullptr, "matcher case stmt exists");
  const sputnik::ast::Expr *dispatch = node_field(*stmt, "expr");
  expect(dispatch != nullptr && dispatch->kind == "HMatchDispatch",
         "matcher case lowers to HMatchDispatch");
  const sputnik::ast::Expr *arm0 = list_item(*dispatch, "arms", 0);
  expect(arm0 != nullptr, "matcher arm exists");
  const sputnik::ast::Expr *pattern0 = node_field(*arm0, "pattern");
  const sputnik::ast::Expr *compiled0 = node_field(*arm0, "compiled_pattern");
  expect(pattern0 != nullptr && pattern0->kind == "PatMatcherExpr",
         "matcher fallback preserved structurally");
  expect(string_field(*pattern0, "expr_text") == "limit + 1",
         "matcher expr text preserved");
  expect(compiled0 != nullptr && compiled0->kind == "HCompiledPattern",
         "matcher compiled pattern exists");
  expect(node_field(*compiled0, "pattern_ir") != nullptr &&
             node_field(*compiled0, "pattern_ir")->kind == "PIrMatcherExpr",
         "matcher fallback compiles to matcher IR");
  expect(
      node_field(*compiled0, "match_program") != nullptr &&
          node_field(*node_field(*compiled0, "match_program"), "root") !=
              nullptr &&
          node_field(*node_field(*compiled0, "match_program"), "root")->kind ==
              "PMatcherExpr",
      "matcher fallback compiles to matcher program");
  const sputnik::ast::Expr *matcher_ir = node_field(*compiled0, "pattern_ir");
  const sputnik::ast::Expr *matcher_prog =
      node_field(*node_field(*compiled0, "match_program"), "root");
  expect(matcher_ir != nullptr &&
             node_field(*matcher_ir, "matcher_expr") != nullptr &&
             contains_kind(*node_field(*matcher_ir, "matcher_expr"), "HSend"),
         "matcher IR carries lowered matcher expr");
  expect(matcher_ir != nullptr &&
             node_field(*matcher_ir, "matcher_expr") != nullptr &&
             contains_kind(*node_field(*matcher_ir, "matcher_expr"),
                           "HLoadLocal"),
         "matcher IR resolves a synthetic matcher name to its local slot");
  expect(matcher_prog != nullptr &&
             node_field(*matcher_prog, "matcher_expr") != nullptr &&
             contains_kind(*node_field(*matcher_prog, "matcher_expr"), "HSend"),
         "matcher program carries lowered matcher expr");
}

void test_qualified_const_pattern_lowering() {
  const sputnik::hir::Program program =
      lower_ok("import provider\n"
               "def classify(value):\n"
               "  case value:\n"
               "    when provider.Entry:\n"
               "      1\n"
               "    else:\n"
               "      0\n");
  const sputnik::hir::Procedure *classify =
      procedure_by_name(program, "classify");
  expect(classify != nullptr, "qualified matcher procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*classify->body, "items", 0);
  const sputnik::ast::Expr *dispatch =
      stmt == nullptr ? nullptr : node_field(*stmt, "expr");
  const sputnik::ast::Expr *arm =
      dispatch == nullptr ? nullptr : list_item(*dispatch, "arms", 0);
  const sputnik::ast::Expr *compiled =
      arm == nullptr ? nullptr : node_field(*arm, "compiled_pattern");
  const sputnik::ast::Expr *program_node =
      compiled == nullptr ? nullptr : node_field(*compiled, "match_program");
  const sputnik::ast::Expr *root =
      program_node == nullptr ? nullptr : node_field(*program_node, "root");
  expect(root != nullptr && root->kind == "PConstMatch",
         "lowercase module alias with uppercase leaf is a constant pattern");
  expect(root != nullptr && string_field(*root, "path") == "provider.Entry",
         "qualified constant pattern preserves its complete class path");
}

void test_dynamic_pattern_compilation() {
  const sputnik::hir::Program program = lower_ok("def choose(x):\n"
                                               "  case x:\n"
                                               "    when String:\n"
                                               "      x\n");
  const sputnik::hir::Procedure *choose = procedure_by_name(program, "choose");
  expect(choose != nullptr, "dynamic choose procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*choose->body, "items", 0);
  expect(stmt != nullptr, "dynamic case stmt exists");
  const sputnik::ast::Expr *dispatch = node_field(*stmt, "expr");
  expect(dispatch != nullptr && dispatch->kind == "HMatchDispatch",
         "dynamic case lowers to HMatchDispatch");
  const sputnik::ast::Expr *arm0 = list_item(*dispatch, "arms", 0);
  expect(arm0 != nullptr, "dynamic arm exists");
  const sputnik::ast::Expr *pattern0 = node_field(*arm0, "pattern");
  const sputnik::ast::Expr *compiled0 = node_field(*arm0, "compiled_pattern");
  expect(pattern0 != nullptr && pattern0->kind == "PatConst",
         "constant pattern preserved at pattern layer");
  expect(compiled0 != nullptr && compiled0->kind == "HCompiledPattern",
         "constant compiled pattern exists");
  expect(node_field(*compiled0, "pattern_ir") != nullptr &&
             node_field(*compiled0, "pattern_ir")->kind == "PIrConst",
         "constant pattern compiles to const IR");
  expect(string_field(*pattern0, "path") == "String",
         "constant pattern path preserved");
  expect(string_field(*node_field(*compiled0, "pattern_ir"), "path") ==
             "String",
         "constant IR path preserved");
}

void test_advanced_pattern_lowering() {
  const sputnik::hir::Program program =
      lower_ok("def classify(shape, x):\n"
               "  case shape:\n"
               "    when whole as (Point(^x, y) | Rect(x: ^x, y: y)):\n"
               "      y\n"
               "    when {a:, **rest}:\n"
               "      rest\n"
               "    when pattern(route(\"/users/:id\")) with {id:, **null}:\n"
               "      id\n"
               "    else:\n"
               "      shape\n");
  const sputnik::hir::Procedure *classify =
      procedure_by_name(program, "classify");
  expect(classify != nullptr, "advanced classify procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*classify->body, "items", 0);
  expect(stmt != nullptr, "advanced case stmt exists");
  const sputnik::ast::Expr *dispatch = node_field(*stmt, "expr");
  expect(dispatch != nullptr && dispatch->kind == "HMatchDispatch",
         "advanced case lowers to HMatchDispatch");

  const sputnik::ast::Expr *arm0 = list_item(*dispatch, "arms", 0);
  const sputnik::ast::Expr *arm1 = list_item(*dispatch, "arms", 1);
  const sputnik::ast::Expr *arm2 = list_item(*dispatch, "arms", 2);
  expect(arm0 != nullptr && arm1 != nullptr && arm2 != nullptr,
         "advanced arms exist");

  const sputnik::ast::Expr *pattern0 = node_field(*arm0, "pattern");
  expect(pattern0 != nullptr && pattern0->kind == "PatAs",
         "as-pattern lowered structurally");
  expect(string_field(*pattern0, "bind_name") == "whole",
         "as-pattern bind name");
  const sputnik::ast::Expr *inner0 = node_field(*pattern0, "inner");
  expect(inner0 != nullptr && inner0->kind == "PatOr", "or-pattern inner");
  const sputnik::ast::Expr *or_alt0 = list_item(*inner0, "alternatives", 0);
  const sputnik::ast::Expr *or_alt1 = list_item(*inner0, "alternatives", 1);
  expect(or_alt0 != nullptr && or_alt1 != nullptr, "or alternatives exist");
  expect(or_alt0->kind == "PatHead" && or_alt1->kind == "PatHead",
         "or alternatives are head patterns");
  expect(list_item(*or_alt0, "pos_args", 0) != nullptr &&
             list_item(*or_alt0, "pos_args", 0)->kind == "PatPin",
         "pin pattern preserved");

  const sputnik::ast::Expr *compiled0 = node_field(*arm0, "compiled_pattern");
  expect(compiled0 != nullptr && compiled0->kind == "HCompiledPattern",
         "advanced compiled pattern exists");
  expect(node_field(*compiled0, "pattern_ir") != nullptr &&
             node_field(*compiled0, "pattern_ir")->kind == "PIrAs",
         "advanced compiled as IR");

  const sputnik::ast::Expr *pattern1 = node_field(*arm1, "pattern");
  expect(pattern1 != nullptr && pattern1->kind == "PatMap",
         "map-rest pattern preserved");
  expect(string_field(*pattern1, "rest_mode") == "bind_rest(rest)",
         "map-rest bind mode");
  const sputnik::ast::Expr *compiled1 = node_field(*arm1, "compiled_pattern");
  const sputnik::ast::Expr *compiled1_ir =
      compiled1 == nullptr ? nullptr : node_field(*compiled1, "pattern_ir");
  expect(compiled1_ir != nullptr && compiled1_ir->kind == "PIrMap",
         "map-rest compiled IR");
  expect(
      node_field(*compiled1, "match_program") != nullptr &&
          node_field(*node_field(*compiled1, "match_program"), "root") !=
              nullptr &&
          node_field(*node_field(*compiled1, "match_program"), "root")->kind ==
              "PMap",
      "map-rest compiled match program");
  expect(string_field(*compiled1_ir, "rest_kind") == "capture",
         "map-rest IR rest kind");
  expect(bool_field(*compiled1_ir, "capture_rest"),
         "map-rest IR marks capture_rest");
  expect(!bool_field(*compiled1_ir, "strict_map"),
         "map-rest IR is not strict map");
  expect(!bool_field(*compiled1_ir, "ignore_rest"),
         "map-rest IR does not ignore rest");
  expect(bool_field(*compiled1_ir, "needs_full_map"),
         "map-rest IR requires full map");
  expect(string_field(*compiled1_ir, "rest_binding") == "rest",
         "map-rest IR carries rest binding");
  expect(list_item(*compiled1_ir, "requested_keys", 0) != nullptr &&
             string_field(*list_item(*compiled1_ir, "requested_keys", 0),
                          "name") == "a",
         "map-rest IR requested key");

  const sputnik::ast::Expr *pattern2 = node_field(*arm2, "pattern");
  expect(pattern2 != nullptr && pattern2->kind == "PatDynamic",
         "dynamic pattern object preserved");
  expect(string_field(*pattern2, "matcher_text") == "route(\"/users/:id\")",
         "dynamic matcher text");
  const sputnik::ast::Expr *export_map =
      node_field(*pattern2, "export_map_pattern");
  expect(export_map != nullptr && export_map->kind == "PatMap",
         "dynamic export map preserved");
  expect(string_field(*export_map, "rest_mode") == "strict_null",
         "dynamic export map strict-null");
  const sputnik::ast::Expr *compiled2 = node_field(*arm2, "compiled_pattern");
  const sputnik::ast::Expr *compiled2_ir =
      compiled2 == nullptr ? nullptr : node_field(*compiled2, "pattern_ir");
  expect(compiled2_ir != nullptr && compiled2_ir->kind == "PIrDynamic",
         "dynamic pattern compiles to dynamic IR");
  expect(
      node_field(*compiled2, "match_program") != nullptr &&
          node_field(*node_field(*compiled2, "match_program"), "root") !=
              nullptr &&
          node_field(*node_field(*compiled2, "match_program"), "root")->kind ==
              "PDynamic",
      "dynamic pattern compiles to dynamic match program");
  expect(string_field(*compiled2_ir, "protocol") == "DynamicMatchResult",
         "dynamic IR protocol tag");
  expect(string_field(*compiled2_ir, "binding_mode") == "map_pattern",
         "dynamic IR binding mode");
  expect(!bool_field(*compiled2_ir, "requires_empty_bindings"),
         "dynamic IR with map does not require empty bindings");
  expect(node_field(*compiled2_ir, "matcher_expr") != nullptr &&
             contains_kind(*node_field(*compiled2_ir, "matcher_expr"), "HCall"),
         "dynamic IR carries lowered matcher expr");
  const sputnik::ast::Expr *compiled_export_map =
      node_field(*compiled2_ir, "export_map_pattern");
  expect(compiled_export_map != nullptr &&
             compiled_export_map->kind == "PIrMap",
         "dynamic export map compiles");
  expect(string_field(*compiled_export_map, "rest_kind") == "strict_null",
         "dynamic export map IR rest kind");
  expect(bool_field(*compiled_export_map, "strict_map"),
         "dynamic export map IR marks strict map");
  expect(!bool_field(*compiled_export_map, "capture_rest"),
         "dynamic export map IR does not capture rest");
  expect(!bool_field(*compiled_export_map, "ignore_rest"),
         "dynamic export map IR does not ignore rest");
  expect(bool_field(*compiled_export_map, "needs_full_map"),
         "dynamic export map IR requires full map");
  expect(list_item(*compiled_export_map, "requested_keys", 0) != nullptr &&
             string_field(*list_item(*compiled_export_map, "requested_keys", 0),
                          "name") == "id",
         "dynamic export map IR requested key");
  const sputnik::ast::Expr *compiled2_program =
      node_field(*node_field(*compiled2, "match_program"), "root");
  expect(compiled2_program != nullptr &&
             node_field(*compiled2_program, "matcher_expr") != nullptr &&
             contains_kind(*node_field(*compiled2_program, "matcher_expr"),
                           "HCall"),
         "dynamic match program carries lowered matcher expr");
}

void test_block_param_pattern_lowering() {
  const sputnik::hir::Program program =
      lower_ok("def transform(xs):\n"
               "  xs.map |[head, *tail]|: head\n");
  const sputnik::hir::Procedure *transform =
      procedure_by_name(program, "transform");
  expect(transform != nullptr, "transform procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*transform->body, "items", 0);
  expect(stmt != nullptr, "transform stmt exists");
  const sputnik::ast::Expr *send_expr = node_field(*stmt, "expr");
  expect(send_expr != nullptr && send_expr->kind == "HSend",
         "block pattern send exists");
  const sputnik::ast::Expr *closure = node_field(*send_expr, "block");
  expect(closure != nullptr && closure->kind == "HClosure",
         "block pattern closure exists");
  const sputnik::ast::Expr *signature = node_field(*closure, "signature");
  expect(signature != nullptr, "block pattern closure signature exists");
  expect(list_item(*signature, "params", 0) != nullptr &&
             string_field(*list_item(*signature, "params", 0), "local_name") ==
                 "__arg0",
         "complex pattern block param uses synthetic arg slot");
  const sputnik::ast::Expr *param_pattern =
      list_item(*closure, "param_patterns", 0);
  expect(param_pattern != nullptr && param_pattern->kind == "HParamPattern",
         "block param pattern metadata exists");
  expect(string_field(*param_pattern, "param_slot") == "__arg0",
         "block param pattern slot");
  const sputnik::ast::Expr *pattern = node_field(*param_pattern, "pattern");
  const sputnik::ast::Expr *compiled =
      node_field(*param_pattern, "compiled_pattern");
  expect(pattern != nullptr && pattern->kind == "PatList",
         "block param list pattern preserved");
  expect(compiled != nullptr &&
             node_field(*compiled, "pattern_ir") != nullptr &&
             node_field(*compiled, "pattern_ir")->kind == "PIrList",
         "block param list pattern compiled");
  expect(
      node_field(*compiled, "match_program") != nullptr &&
          node_field(*node_field(*compiled, "match_program"), "root") !=
              nullptr &&
          node_field(*node_field(*compiled, "match_program"), "root")->kind ==
              "PSeqList",
      "block param list match program");
}

void test_simple_block_param_pattern_slot() {
  const sputnik::hir::Program program = lower_ok("def transform(xs):\n"
                                               "  xs.map |x|: x\n");
  const sputnik::hir::Procedure *transform =
      procedure_by_name(program, "transform");
  expect(transform != nullptr, "simple transform procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*transform->body, "items", 0);
  expect(stmt != nullptr, "simple transform stmt exists");
  const sputnik::ast::Expr *send_expr = node_field(*stmt, "expr");
  expect(send_expr != nullptr && send_expr->kind == "HSend",
         "simple block send exists");
  const sputnik::ast::Expr *closure = node_field(*send_expr, "block");
  expect(closure != nullptr && closure->kind == "HClosure",
         "simple block closure exists");
  const sputnik::ast::Expr *param_pattern =
      list_item(*closure, "param_patterns", 0);
  expect(param_pattern != nullptr && param_pattern->kind == "HParamPattern",
         "simple block param pattern metadata exists");
  expect(string_field(*param_pattern, "param_slot") == "x",
         "simple block param slot follows actual local");
  const sputnik::ast::Expr *pattern = node_field(*param_pattern, "pattern");
  expect(pattern != nullptr && pattern->kind == "PatBind",
         "simple block param pattern preserved");
}

void test_pattern_assignment_lowering() {
  const sputnik::hir::Program program = lower_ok("def unpack(values):\n"
                                               "  [head, *tail] = values\n");
  const sputnik::hir::Procedure *unpack = procedure_by_name(program, "unpack");
  expect(unpack != nullptr, "unpack procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*unpack->body, "items", 0);
  expect(stmt != nullptr, "pattern assign stmt exists");
  const sputnik::ast::Expr *expr = node_field(*stmt, "expr");
  expect(expr != nullptr && expr->kind == "HPatternAssign",
         "pattern assignment lowers to HPatternAssign");
  expect(string_field(*expr, "fail_mode") == "match_error",
         "pattern assignment fail mode");
  const sputnik::ast::Expr *pattern = node_field(*expr, "pattern");
  const sputnik::ast::Expr *compiled = node_field(*expr, "compiled_pattern");
  expect(pattern != nullptr && pattern->kind == "PatList",
         "pattern assignment pattern preserved");
  expect(compiled != nullptr &&
             node_field(*compiled, "pattern_ir") != nullptr &&
             node_field(*compiled, "pattern_ir")->kind == "PIrList",
         "pattern assignment compiled list IR");
  expect(
      node_field(*compiled, "match_program") != nullptr &&
          node_field(*node_field(*compiled, "match_program"), "root") !=
              nullptr &&
          node_field(*node_field(*compiled, "match_program"), "root")->kind ==
              "PSeqList",
      "pattern assignment compiled list match program");
  expect(node_field(*expr, "value") != nullptr &&
             bool_field(*node_field(*expr, "value"), "bare_identifier"),
         "pattern assignment rhs lowered");
}

void test_index_assignment_lowering() {
  const sputnik::hir::Program program = lower_ok("def replace(xs):\n"
                                               "  xs[1] = 9\n");
  const sputnik::hir::Procedure *replace =
      procedure_by_name(program, "replace");
  expect(replace != nullptr, "replace procedure exists");
  const sputnik::ast::Expr *stmt = list_item(*replace->body, "items", 0);
  expect(stmt != nullptr, "index assignment stmt exists");
  const sputnik::ast::Expr *expr = node_field(*stmt, "expr");
  expect(expr != nullptr && expr->kind == "HSend",
         "index assignment lowers to HSend");
  expect(string_field(*expr, "selector") == "[]=",
         "index assignment selector");
  expect(node_field(*expr, "receiver") != nullptr &&
             bool_field(*node_field(*expr, "receiver"), "bare_identifier"),
         "index assignment receiver lowered");
  expect(list_item(*expr, "pos_args", 0) != nullptr &&
             list_item(*expr, "pos_args", 1) != nullptr &&
             list_item(*expr, "pos_args", 2) == nullptr,
         "index assignment has index and value args");
}

void test_default_param_lowering() {
  const sputnik::hir::Program program = lower_ok("def configure(x, y = x + 1):\n"
                                               "  y\n");
  const sputnik::ast::Expr *method = list_item(*program.root, "items", 0);
  expect(method != nullptr && method->kind == "HMethod",
         "configure method exists");
  const sputnik::ast::Expr *signature = node_field(*method, "signature");
  expect(signature != nullptr, "configure signature exists");
  const sputnik::ast::Expr *param = list_item(*signature, "params", 1);
  expect(param != nullptr && bool_field(*param, "has_default"),
         "default param metadata preserved");
  const sputnik::ast::Expr *default_expr = node_field(*param, "default_expr");
  expect(default_expr != nullptr && default_expr->kind == "HSend",
         "default expression lowered to HSend");
  const sputnik::ast::Expr *receiver = node_field(*default_expr, "receiver");
  expect(receiver != nullptr && bool_field(*receiver, "bare_identifier"),
         "default expression reads local slot");
}

void test_v20_9_named_multiblock_lowering() {
  const sputnik::hir::Program program = lower_ok(
      "def request(value, tag:, &success:, &error: null):\n"
      "  value\n"
      "request(1, tag: 2) with:\n"
      "  success |result|:\n"
      "    result\n"
      "  error:\n"
      "    _1\n");

  const sputnik::ast::Expr *method = module_item_by_name(program, "request");
  expect(method != nullptr, "named callable HMethod exists");
  const sputnik::ast::Expr *signature = node_field(*method, "signature");
  const sputnik::ast::Expr *success =
      signature == nullptr ? nullptr : list_item(*signature, "params", 2);
  const sputnik::ast::Expr *error =
      signature == nullptr ? nullptr : list_item(*signature, "params", 3);
  expect(success != nullptr && bool_field(*success, "source_named_callable") &&
             !bool_field(*success, "nullable_named_callable"),
         "required named callable HParam metadata");
  expect(error != nullptr && bool_field(*error, "source_named_callable") &&
             bool_field(*error, "nullable_named_callable") &&
             bool_field(*error, "has_default"),
         "nullable named callable HParam metadata");

  const sputnik::hir::Procedure *init =
      procedure_by_name(program, "__module_init__");
  expect(init != nullptr && init->body != nullptr,
         "multiblock module init exists");
  const sputnik::ast::Expr *call_stmt = nullptr;
  for (int index = 0;; ++index) {
    const sputnik::ast::Expr *item = list_item(*init->body, "items", index);
    if (item == nullptr) {
      break;
    }
    if (item->kind == "HLastSet") {
      const sputnik::ast::Expr *value = node_field(*item, "expr");
      if (value != nullptr && value->kind == "HCall") {
        call_stmt = item;
      }
    }
  }
  expect(call_stmt != nullptr, "multiblock lowers to ordinary HCall");
  const sputnik::ast::Expr *call = node_field(*call_stmt, "expr");
  expect(call != nullptr && bool_field(*call, "source_multiblock"),
         "HCall retains multiblock source metadata");
  expect(node_field(*call, "block") == nullptr,
         "pure multiblock leaves anonymous block slot empty");
  const sputnik::ast::Expr *tag = list_item(*call, "kw_args", 0);
  const sputnik::ast::Expr *success_arg = list_item(*call, "kw_args", 1);
  const sputnik::ast::Expr *error_arg = list_item(*call, "kw_args", 2);
  expect(tag != nullptr && string_field(*tag, "name") == "tag" &&
             !bool_field(*tag, "source_multiblock"),
         "explicit keyword remains before multiblock closure creation");
  expect(success_arg != nullptr &&
             string_field(*success_arg, "name") == "success" &&
             bool_field(*success_arg, "source_multiblock") &&
             node_field(*success_arg, "value") != nullptr &&
             node_field(*success_arg, "value")->kind == "HClosure" &&
             error_arg != nullptr &&
             string_field(*error_arg, "name") == "error" &&
             node_field(*error_arg, "value") != nullptr &&
             node_field(*error_arg, "value")->kind == "HClosure",
         "entries lower top-down into ordinary keyword closures");
}

void test_v20_9_reflective_multiblock_lowering() {
  const sputnik::hir::Program program = lower_ok(
      "def invoke(client):\n"
      "  send(client, :request, 1) with:\n"
      "    success:\n"
      "      _1\n");
  const sputnik::hir::Procedure *invoke = procedure_by_name(program, "invoke");
  const sputnik::ast::Expr *stmt =
      invoke == nullptr ? nullptr : list_item(*invoke->body, "items", 0);
  const sputnik::ast::Expr *send =
      stmt == nullptr ? nullptr : node_field(*stmt, "expr");
  expect(send != nullptr && send->kind == "HSendDyn" &&
             node_field(*send, "selector_expr") != nullptr &&
             bool_field(*send, "source_multiblock"),
         "reflective send accepts a multiblock suffix");
  const sputnik::ast::Expr *arg = list_item(*send, "kw_args", 0);
  expect(arg != nullptr && string_field(*arg, "name") == "success" &&
             node_field(*arg, "value") != nullptr &&
             node_field(*arg, "value")->kind == "HClosure",
         "reflective multiblock uses the ordinary keyword path");
}

void test_dynamic_pattern_without_with_lowering() {
  const sputnik::hir::Program program =
      lower_ok("def classify(shape):\n"
               "  case shape:\n"
               "    when pattern(route(shape)):\n"
               "      shape\n"
               "    else:\n"
               "      null\n");
  const sputnik::hir::Procedure *classify =
      procedure_by_name(program, "classify");
  expect(classify != nullptr, "no-with classify procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*classify->body, "items", 0);
  expect(stmt != nullptr, "no-with case stmt exists");
  const sputnik::ast::Expr *dispatch = node_field(*stmt, "expr");
  expect(dispatch != nullptr && dispatch->kind == "HMatchDispatch",
         "no-with case lowers to HMatchDispatch");

  const sputnik::ast::Expr *arm0 = list_item(*dispatch, "arms", 0);
  expect(arm0 != nullptr, "no-with arm exists");
  const sputnik::ast::Expr *compiled0 = node_field(*arm0, "compiled_pattern");
  const sputnik::ast::Expr *compiled0_ir =
      compiled0 == nullptr ? nullptr : node_field(*compiled0, "pattern_ir");
  expect(compiled0_ir != nullptr && compiled0_ir->kind == "PIrDynamic",
         "no-with dynamic pattern compiles");
  expect(string_field(*compiled0_ir, "protocol") == "DynamicMatchResult",
         "no-with dynamic IR protocol tag");
  expect(string_field(*compiled0_ir, "binding_mode") == "forbid_bindings",
         "no-with dynamic IR binding mode");
  expect(bool_field(*compiled0_ir, "requires_empty_bindings"),
         "no-with dynamic IR requires empty bindings");
  expect(node_field(*compiled0_ir, "export_map_pattern") == nullptr,
         "no-with dynamic IR has no export map");
}

void test_direct_capture_lowering() {
  const sputnik::hir::Program program = lower_ok("def offsetter(δ):\n"
                                               "  values.map: _1 + δ\n");
  const sputnik::hir::Procedure *offsetter =
      procedure_by_name(program, "offsetter");
  expect(offsetter != nullptr, "offsetter procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*offsetter->body, "items", 0);
  expect(stmt != nullptr, "offsetter statement exists");
  const sputnik::ast::Expr *send_expr = node_field(*stmt, "expr");
  expect(send_expr != nullptr && send_expr->kind == "HSend",
         "map call lowers to HSend");
  const sputnik::ast::Expr *closure = node_field(*send_expr, "block");
  expect(closure != nullptr && closure->kind == "HClosure",
         "map block lowers to HClosure");
  const sputnik::ast::Expr *capture = list_item(*closure, "captures", 0);
  expect(capture != nullptr && capture->kind == "HCapture",
         "closure capture node exists");
  expect(string_field(*capture, "slot") == "u0", "direct capture slot");
  expect(string_field(*capture, "name") == "δ", "direct capture name");
  expect(string_field(*capture, "source_kind") == "local",
         "direct capture source kind");
  expect(string_field(*capture, "source_slot") == "l0",
         "direct capture source slot");

  const sputnik::hir::Procedure *block =
      procedure_by_id(program, string_field(*closure, "procedure"));
  expect(block != nullptr, "direct capture block procedure exists");
  expect(block->captures.size() == 1, "direct capture procedure metadata");
  expect(block->captures[0].slot == "u0", "direct capture procedure slot");
  expect(block->captures[0].source_kind == "local",
         "direct capture procedure source kind");

  const sputnik::ast::Expr *block_stmt = list_item(*block->body, "items", 0);
  expect(block_stmt != nullptr, "direct capture block stmt exists");
  const sputnik::ast::Expr *block_expr = node_field(*block_stmt, "expr");
  expect(block_expr != nullptr && block_expr->kind == "HSend",
         "direct capture body lowers to HSend");
  const sputnik::ast::Expr *captured_arg = list_item(*block_expr, "pos_args", 0);
  expect(captured_arg != nullptr && bool_field(*captured_arg, "bare_identifier") &&
             node_field(*captured_arg, "callable")->kind == "HLoadCapture",
         "captured param evaluates its function value if present");
  expect(string_field(*node_field(*captured_arg, "callable"), "slot") == "u0", "captured param slot");
}

void test_indented_block_suffix_lowering() {
  const sputnik::hir::Program program =
      lower_ok("def offsetter(values, delta):\n"
               "  values.map |x|:\n"
               "    doubled = x * 2\n"
               "    doubled + delta\n");
  const sputnik::hir::Procedure *offsetter =
      procedure_by_name(program, "offsetter");
  expect(offsetter != nullptr, "indented block owner procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*offsetter->body, "items", 0);
  expect(stmt != nullptr, "indented block owner statement exists");
  const sputnik::ast::Expr *send_expr = node_field(*stmt, "expr");
  expect(send_expr != nullptr && send_expr->kind == "HSend",
         "indented block map call lowers to HSend");
  const sputnik::ast::Expr *closure = node_field(*send_expr, "block");
  expect(closure != nullptr && closure->kind == "HClosure",
         "indented block lowers to HClosure");
  const sputnik::ast::Expr *capture = list_item(*closure, "captures", 0);
  expect(capture != nullptr && capture->kind == "HCapture",
         "indented block closure capture exists");
  expect(string_field(*capture, "name") == "delta",
         "indented block captures outer local");

  const sputnik::hir::Procedure *block =
      procedure_by_id(program, string_field(*closure, "procedure"));
  expect(block != nullptr, "indented block procedure exists");
  const sputnik::ast::Expr *first = list_item(*block->body, "items", 0);
  const sputnik::ast::Expr *second = list_item(*block->body, "items", 1);
  expect(first != nullptr && first->kind == "HLastSet",
         "indented block first statement lowers");
  expect(second != nullptr && second->kind == "HLastSet",
         "indented block second statement lowers");
  expect(list_item(*block->body, "items", 2) == nullptr,
         "indented block procedure has two statements");
}

void test_bare_callable_block_suffix_lowering() {
  const sputnik::hir::Program program =
      lower_expanded_ok("package app\n"
                        "import provider as api\n"
                        "def invoke():\n"
                        "  api.with_value |value|:\n"
                        "    value\n");
  const sputnik::hir::Procedure *invoke = procedure_by_name(program, "invoke");
  expect(invoke != nullptr, "bare callable block owner exists");
  const sputnik::ast::Expr *stmt = list_item(*invoke->body, "items", 0);
  const sputnik::ast::Expr *call =
      stmt == nullptr ? nullptr : node_field(*stmt, "expr");
  expect(call != nullptr && call->kind == "HCall",
         "leading block suffix lowers to HCall");
  expect(node_field(*call, "block") != nullptr,
         "bare callable HCall carries its block");
}

void test_nested_capture_propagation() {
  const sputnik::hir::Program program = lower_ok("def nest(xs, α):\n"
                                               "  xs.map: _1.filter: α\n");
  const sputnik::hir::Procedure *nest = procedure_by_name(program, "nest");
  expect(nest != nullptr, "nest procedure exists");

  const sputnik::ast::Expr *stmt = list_item(*nest->body, "items", 0);
  expect(stmt != nullptr, "nest statement exists");
  const sputnik::ast::Expr *map_expr = node_field(*stmt, "expr");
  expect(map_expr != nullptr && map_expr->kind == "HSend", "map send exists");
  const sputnik::ast::Expr *outer_closure = node_field(*map_expr, "block");
  expect(outer_closure != nullptr && outer_closure->kind == "HClosure",
         "outer closure exists");

  const sputnik::ast::Expr *outer_capture =
      list_item(*outer_closure, "captures", 0);
  expect(outer_capture != nullptr && outer_capture->kind == "HCapture",
         "outer closure capture exists");
  expect(string_field(*outer_capture, "source_kind") == "local",
         "outer capture comes from method local");
  expect(string_field(*outer_capture, "source_slot") == "l1",
         "outer capture source slot");

  const sputnik::hir::Procedure *outer_block =
      procedure_by_id(program, string_field(*outer_closure, "procedure"));
  expect(outer_block != nullptr, "outer block procedure exists");
  expect(outer_block->captures.size() == 1, "outer block capture metadata");
  expect(outer_block->captures[0].slot == "u0", "outer capture slot");

  const sputnik::ast::Expr *outer_stmt =
      list_item(*outer_block->body, "items", 0);
  expect(outer_stmt != nullptr, "outer block stmt exists");
  const sputnik::ast::Expr *filter_expr = node_field(*outer_stmt, "expr");
  expect(filter_expr != nullptr && filter_expr->kind == "HSend",
         "filter send exists");
  const sputnik::ast::Expr *inner_closure = node_field(*filter_expr, "block");
  expect(inner_closure != nullptr && inner_closure->kind == "HClosure",
         "inner closure exists");

  const sputnik::ast::Expr *inner_capture =
      list_item(*inner_closure, "captures", 0);
  expect(inner_capture != nullptr && inner_capture->kind == "HCapture",
         "inner closure capture exists");
  expect(string_field(*inner_capture, "source_kind") == "capture",
         "inner closure captures from outer capture");
  expect(string_field(*inner_capture, "source_slot") == "u0",
         "inner closure capture source slot");

  const sputnik::hir::Procedure *inner_block =
      procedure_by_id(program, string_field(*inner_closure, "procedure"));
  expect(inner_block != nullptr, "inner block procedure exists");
  expect(inner_block->captures.size() == 1, "inner block capture metadata");
  const sputnik::ast::Expr *inner_stmt =
      list_item(*inner_block->body, "items", 0);
  expect(inner_stmt != nullptr, "inner block stmt exists");
  const sputnik::ast::Expr *inner_expr = node_field(*inner_stmt, "expr");
  expect(inner_expr != nullptr && bool_field(*inner_expr, "bare_identifier"),
         "inner body loads propagated capture");
  expect(string_field(*node_field(*inner_expr, "callable"), "slot") == "u0", "inner body capture slot");
}

void test_property_lowering() {
  const sputnik::hir::Program program =
      lower_ok("prop answer: 42\n"
               "answer\n"
               "class User:\n"
               "  prop full_name:\n"
               "    get: @first\n"
               "    set(value): @first = value\n"
               "user.full_name\n"
               "user.full_name = \"Ada\"\n");

  const sputnik::ast::Expr *answer = module_item_by_name(program, "answer");
  expect(answer != nullptr && answer->kind == "HMethod",
         "module property lowers to HMethod");
  expect(bool_field(*answer, "property_getter"),
         "module property getter flag");
  expect(string_field(*answer, "dispatch_side") == "module",
         "module property dispatch side");

  const sputnik::ast::Expr *user_class = module_item_by_name(program, "User");
  expect(user_class != nullptr && user_class->kind == "HClass",
         "property class exists");
  const sputnik::ast::Expr *full_name = list_item(*user_class, "body", 0);
  expect(full_name != nullptr && full_name->kind == "HMethod",
         "class property getter lowers to HMethod");
  expect(bool_field(*full_name, "property_getter"),
         "class property getter flag");
  const sputnik::ast::Expr *full_name_setter =
      list_item(*user_class, "body", 1);
  expect(full_name_setter != nullptr && full_name_setter->kind == "HMethod",
         "class property setter lowers to HMethod");
  expect(bool_field(*full_name_setter, "property_setter"),
         "class property setter flag");
  expect(string_field(*full_name_setter, "name") == "full_name=",
         "class property setter selector");

  const sputnik::hir::Procedure *module_init =
      procedure_by_name(program, "__module_init__");
  expect(module_init != nullptr, "module init exists for property lowering");
  expect(contains_kind(*module_init->body, "HCall"),
         "bare property name lowers to getter call");
  const sputnik::ast::Expr *send =
      find_kind_with_bool(*module_init->body, "HSend", "property_access");
  expect(send != nullptr,
         "bare member access carries property_access marker");
  const sputnik::ast::Expr *setter_send =
      find_kind_with_bool(*module_init->body, "HSend", "property_assignment");
  expect(setter_send != nullptr &&
             string_field(*setter_send, "selector") == "full_name=",
         "member assignment carries property_assignment marker");

  const sputnik::hir::Program attr_program =
      lower_ok("class Box:\n"
               "  attr var value from @raw_value\n");
  const sputnik::ast::Expr *box_class = module_item_by_name(attr_program, "Box");
  expect(box_class != nullptr && box_class->kind == "HClass",
         "attr class exists");
  const sputnik::ast::Expr *value_getter = list_item(*box_class, "body", 0);
  expect(value_getter != nullptr && value_getter->kind == "HMethod",
         "attr getter lowers to HMethod");
  expect(bool_field(*value_getter, "property_getter"),
         "attr getter property flag");
  expect(bool_field(*value_getter, "attr_reader"),
         "attr getter direct-reader marker");
  const sputnik::ast::Expr *value_setter = list_item(*box_class, "body", 1);
  expect(value_setter != nullptr && value_setter->kind == "HMethod",
         "attr setter lowers to HMethod");
  expect(bool_field(*value_setter, "property_setter"),
         "attr setter property flag");
}

void test_implicit_self_bare_name_lowering() {
  const sputnik::hir::Program inherited =
      lower_ok("class Base:\n"
               "  def params(): 41\n"
               "class Child < Base:\n"
               "  def action(): params\n");
  const sputnik::hir::Procedure *action =
      procedure_by_name(inherited, "action");
  expect(action != nullptr, "inherited bare-name action procedure exists");
  const sputnik::ast::Expr *action_stmt =
      list_item(*action->body, "items", 0);
  const sputnik::ast::Expr *action_expr =
      action_stmt == nullptr ? nullptr : node_field(*action_stmt, "expr");
  expect(action_expr != nullptr && action_expr->kind == "HSend",
         "unresolved bare name in object method lowers to HSend");
  expect(string_field(*action_expr, "selector") == "params",
         "implicit self send keeps bare selector");
  expect(bool_field(*action_expr, "property_access"),
         "implicit self bare name uses nullary property-access semantics");
  const sputnik::ast::Expr *receiver = node_field(*action_expr, "receiver");
  expect(receiver != nullptr && receiver->kind == "HSelf",
         "implicit bare-name receiver is self");

  const sputnik::hir::Program shadowed =
      lower_ok("class Base:\n"
               "  def params(): 41\n"
               "class Child < Base:\n"
               "  def action():\n"
               "    params = 7\n"
               "    params\n");
  const sputnik::hir::Procedure *shadowed_action =
      procedure_by_name(shadowed, "action");
  expect(shadowed_action != nullptr, "shadowed action procedure exists");
  const sputnik::ast::Expr *shadowed_stmt =
      list_item(*shadowed_action->body, "items", 1);
  const sputnik::ast::Expr *shadowed_expr =
      shadowed_stmt == nullptr ? nullptr : node_field(*shadowed_stmt, "expr");
  expect(shadowed_expr != nullptr && bool_field(*shadowed_expr, "bare_identifier"),
         "lexical local shadows implicit self member");

  const sputnik::hir::Program module_function =
      lower_ok("def action(): params\n");
  const sputnik::hir::Procedure *module_action =
      procedure_by_name(module_function, "action");
  const sputnik::ast::Expr *module_stmt =
      module_action == nullptr ? nullptr
                               : list_item(*module_action->body, "items", 0);
  const sputnik::ast::Expr *module_expr =
      module_stmt == nullptr ? nullptr : node_field(*module_stmt, "expr");
  expect(module_expr != nullptr && bool_field(*module_expr, "bare_identifier") &&
             node_field(*module_expr, "callable")->kind == "HLoadName",
         "bare name without object self remains unresolved name lookup");
}

void test_bodyless_class_lowering() {
  const sputnik::hir::Program program =
      lower_ok("class Empty\n"
               "mixin Blank\n");

  const sputnik::ast::Expr *empty_class = module_item_by_name(program, "Empty");
  expect(empty_class != nullptr && empty_class->kind == "HClass",
         "bodyless class lowers to HClass");
  expect(list_item(*empty_class, "body", 0) == nullptr,
         "bodyless class has no member list entries");

  const sputnik::ast::Expr *blank_mixin = module_item_by_name(program, "Blank");
  expect(blank_mixin != nullptr && blank_mixin->kind == "HMixin",
         "bodyless mixin lowers to HMixin");
  expect(list_item(*blank_mixin, "body", 0) == nullptr,
         "bodyless mixin has no member list entries");
}

void test_try_rescue_ensure_lowering() {
  const sputnik::hir::Program program =
      lower_ok("try:\n"
               "  raise \"boom\"\n"
               "rescue |e|:\n"
               "  e\n"
               "ensure:\n"
               "  1\n");

  const sputnik::hir::Procedure *module_init =
      procedure_by_name(program, "__module_init__");
  expect(module_init != nullptr, "module init exists for try lowering");
  expect(contains_kind(*module_init->body, "HTry"), "HTry is emitted");
  expect(contains_kind(*module_init->body, "HRaise"), "HRaise is emitted");

  const sputnik::ast::Expr *stmt = list_item(*module_init->body, "items", 0);
  expect(stmt != nullptr && stmt->kind == "HLastSet", "try stmt lowers");
  const sputnik::ast::Expr *try_expr = node_field(*stmt, "expr");
  expect(try_expr != nullptr && try_expr->kind == "HTry",
         "try expression is HLastSet payload");
  expect(bool_field(*try_expr, "has_ensure"), "HTry keeps ensure flag");
  const sputnik::ast::Expr *rescue = list_item(*try_expr, "rescues", 0);
  expect(rescue != nullptr && rescue->kind == "HRescue",
         "HRescue is emitted");
  expect(string_field(*rescue, "binding") == "e",
         "HRescue keeps exception binding");

  bool found_rescue_local = false;
  for (const sputnik::hir::ProcedureLocal &local : module_init->locals) {
    if (local.name == "e" && local.role == "rescue_binding") {
      found_rescue_local = true;
    }
  }
  expect(found_rescue_local, "rescue binding becomes procedure local");
}

void test_throw_catch_lowering() {
  const sputnik::hir::Program program =
      lower_ok("catch :enough:\n"
               "  throw :enough, 42\n");

  const sputnik::hir::Procedure *module_init =
      procedure_by_name(program, "__module_init__");
  expect(module_init != nullptr, "module init exists for catch lowering");
  expect(contains_kind(*module_init->body, "HCatch"), "HCatch is emitted");
  expect(contains_kind(*module_init->body, "HThrow"), "HThrow is emitted");

  const sputnik::ast::Expr *stmt = list_item(*module_init->body, "items", 0);
  expect(stmt != nullptr && stmt->kind == "HLastSet", "catch stmt lowers");
  const sputnik::ast::Expr *catch_expr = node_field(*stmt, "expr");
  expect(catch_expr != nullptr && catch_expr->kind == "HCatch",
         "catch expression is HLastSet payload");
  expect(node_field(*catch_expr, "tag") != nullptr,
         "HCatch keeps tag expression");
  expect(node_field(*catch_expr, "body") != nullptr,
         "HCatch keeps body expression");
}

} // namespace

int main() {
  test_method_and_send_lowering();
  test_module_def_materializes_callable_binding();
  test_module_def_closure_captures_prior_function();
  test_module_def_closure_captures_self();
  test_module_clause_def_materializes_callable_binding();
  test_safe_navigation_lowering();
  test_safe_call_and_index_lowering();
  test_optional_index_lowering();
  test_builtin_send_lowering();
  test_kernel_watch_lowering();
  test_collection_literal_lowering();
  test_inline_conditional_and_conditional_literal_lowering();
  test_conditional_chain_lowering();
  test_string_interpolation_lowering();
  test_shadowed_send_stays_call();
  test_w13_operator_lowering();
  test_compare_chain_lowering();
  test_clause_method_lowering();
  test_case_pattern_lowering();
  test_case_matcher_expr_lowering();
  test_qualified_const_pattern_lowering();
  test_dynamic_pattern_compilation();
  test_advanced_pattern_lowering();
  test_block_param_pattern_lowering();
  test_simple_block_param_pattern_slot();
  test_pattern_assignment_lowering();
  test_index_assignment_lowering();
  test_default_param_lowering();
  test_v20_9_named_multiblock_lowering();
  test_v20_9_reflective_multiblock_lowering();
  test_dynamic_pattern_without_with_lowering();
  test_direct_capture_lowering();
  test_indented_block_suffix_lowering();
  test_bare_callable_block_suffix_lowering();
  test_nested_capture_propagation();
  test_property_lowering();
  test_implicit_self_bare_name_lowering();
  test_bodyless_class_lowering();
  test_try_rescue_ensure_lowering();
  test_throw_catch_lowering();
  std::cout << "hir_tests: ok\n";
  return 0;
}
