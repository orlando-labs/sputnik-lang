#include "frontend/lexer/lexer.h"
#include "frontend/parser/parser.h"
#include "frontend/templates/templates.h"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

namespace {

using sputnik::ast::Expr;

std::unique_ptr<Expr> parse_ok(const std::string &source) {
  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }

  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseResult parse_result = parser.parse_expression_unit();
  if (!parse_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(parse_result.diagnostics);
    std::exit(1);
  }
  return std::move(parse_result.expr);
}

sputnik::parser::ParseResult parse_raw(const std::string &source) {
  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }

  sputnik::parser::Parser parser(lex_result.tokens);
  return parser.parse_expression_unit();
}

sputnik::parser::ParseModuleResult parse_module_raw(const std::string &source) {
  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }

  sputnik::parser::Parser parser(lex_result.tokens);
  return parser.parse_module_unit();
}

const Expr &node_field(const Expr &expr, const std::string &name) {
  for (const sputnik::ast::NodeField &field : expr.node_fields) {
    if (field.name == name) {
      return *field.value;
    }
  }
  std::cerr << "missing node field " << name << " on " << expr.kind << "\n";
  std::exit(1);
}

const std::string &string_field(const Expr &expr, const std::string &name) {
  for (const sputnik::ast::StringField &field : expr.string_fields) {
    if (field.name == name) {
      return field.value;
    }
  }
  std::cerr << "missing string field " << name << " on " << expr.kind << "\n";
  std::exit(1);
}

bool bool_field(const Expr &expr, const std::string &name) {
  for (const sputnik::ast::BoolField &field : expr.bool_fields) {
    if (field.name == name) {
      return field.value;
    }
  }
  std::cerr << "missing bool field " << name << " on " << expr.kind << "\n";
  std::exit(1);
}

void collect_placeholder_names(const Expr &expr,
                               std::vector<std::string> *names) {
  if (expr.kind == "AstPlaceholder") {
    names->push_back(string_field(expr, "name"));
  }
  for (const sputnik::ast::NodeField &field : expr.node_fields) {
    if (field.value != nullptr) {
      collect_placeholder_names(*field.value, names);
    }
  }
  for (const sputnik::ast::ListField &field : expr.list_fields) {
    for (const std::unique_ptr<Expr> &value : field.values) {
      collect_placeholder_names(*value, names);
    }
  }
}

const sputnik::ast::ListField &list_field(const Expr &expr,
                                        const std::string &name) {
  for (const sputnik::ast::ListField &field : expr.list_fields) {
    if (field.name == name) {
      return field;
    }
  }
  std::cerr << "missing list field " << name << " on " << expr.kind << "\n";
  std::exit(1);
}

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "parser test failed: " << message << "\n";
    std::exit(1);
  }
}

bool has_diagnostic(const sputnik::parser::ParseResult &result,
                    const std::string &code) {
  for (const sputnik::lexer::Diagnostic &diagnostic : result.diagnostics) {
    if (diagnostic.code == code) {
      return true;
    }
  }
  return false;
}

bool has_diagnostic(const sputnik::parser::ParseModuleResult &result,
                    const std::string &code) {
  for (const sputnik::lexer::Diagnostic &diagnostic : result.diagnostics) {
    if (diagnostic.code == code) {
      return true;
    }
  }
  return false;
}

void test_precedence() {
  auto coalesce = parse_ok("x = a ?? b ?? c or d and e == f\n");
  const Expr &value = node_field(*coalesce, "right");
  expect(string_field(value, "op") == "??", "coalescing binds above assignment");
  const Expr &right = node_field(value, "right");
  expect(string_field(right, "op") == "??", "coalescing associates right");
  const Expr &logical = node_field(right, "right");
  expect(string_field(logical, "op") == "or", "or binds above coalescing");
  expect(string_field(node_field(logical, "right"), "op") == "and",
         "and still binds above or");
  expect(parse_module_raw("x = null\n  ?? false\n  ?? 1\n").ok(),
         "coalescing supports indented operator continuation");
  expect(!parse_raw("a ??\n").ok(), "coalescing requires a right operand");
  std::unique_ptr<Expr> expr = parse_ok("x + 1 * 2\n");
  expect(expr->kind == "AstBinary", "top-level binary");
  expect(string_field(*expr, "op") == "+", "addition remains outer op");
  expect(node_field(*expr, "right").kind == "AstBinary",
         "multiplication binds tighter");
  expect(string_field(node_field(*expr, "right"), "op") == "*",
         "multiplication op");
}

void test_compound_assignment() {
  for (const std::string &op : {std::string("?="), std::string("or=")}) {
    auto conditional = parse_ok("x " + op + " y " + op + " z or 1\n");
    expect(conditional->kind == "AstAssign" &&
               string_field(*conditional, "op") == op,
           "conditional assignment parses");
    const Expr &right = node_field(*conditional, "right");
    expect(right.kind == "AstAssign" && string_field(right, "op") == op,
           "conditional assignment associates right");
    expect(node_field(right, "right").kind == "AstBinary",
           "or binds tighter than conditional assignment");
    auto module = parse_module_raw("xs[i] " + op + " 1\n");
    expect(module.ok(), "indexed conditional assignment module parses");
    auto optional = parse_raw("xs[?i] " + op + " 1\n");
    expect(has_diagnostic(optional, "E_OPTIONAL_BRACKET_ASSIGNMENT"),
           "optional bracket remains read-only for conditional assignment");
    expect(!parse_raw("1 " + op + " 2\n").ok(),
           "conditional assignment requires an assignable target");
  }
  expect(parse_module_raw("a?=1\nready? = false\nready??=true\n").ok(),
         "compact null assignment and predicate bindings parse");
  std::unique_ptr<Expr> expr = parse_ok("x += 1\n");
  expect(expr->kind == "AstAssign", "compound assignment parses");
  expect(string_field(*expr, "op") == "+=", "compound assignment op");
  expect(node_field(*expr, "left").kind == "AstName",
         "compound assignment left");
  expect(node_field(*expr, "right").kind == "AstLiteral",
         "compound assignment right");

  sputnik::parser::ParseModuleResult module = parse_module_raw("x += 1\n");
  expect(module.ok(), "compound assignment module parse should not recurse");
  expect(module.items.size() == 1, "compound assignment module item count");
  const Expr &stmt = *module.items[0];
  expect(node_field(stmt, "expr").kind == "AstAssign",
         "compound assignment module expr");
}

void test_new_binary_operators() {
  std::unique_ptr<Expr> floor_div = parse_ok("x // 2\n");
  expect(floor_div->kind == "AstBinary", "floor division parses as binary");
  expect(string_field(*floor_div, "op") == "//", "floor division op");

  std::unique_ptr<Expr> modulo = parse_ok("x % 2\n");
  expect(modulo->kind == "AstBinary", "modulo parses as binary");
  expect(string_field(*modulo, "op") == "%", "modulo op");

  std::unique_ptr<Expr> spaceship = parse_ok("x <=> y\n");
  expect(spaceship->kind == "AstBinary", "spaceship parses as binary");
  expect(string_field(*spaceship, "op") == "<=>", "spaceship op");

  std::unique_ptr<Expr> power = parse_ok("2 ** 3 ** 2\n");
  expect(power->kind == "AstBinary", "power parses as binary");
  expect(string_field(*power, "op") == "**", "power op");
  expect(node_field(*power, "right").kind == "AstBinary",
         "power is right-associative");
  expect(string_field(node_field(*power, "right"), "op") == "**",
         "nested power stays on right");

  std::unique_ptr<Expr> unary_power = parse_ok("-2 ** 2\n");
  expect(unary_power->kind == "AstUnary", "unary minus stays outer");
  expect(node_field(*unary_power, "operand").kind == "AstBinary",
         "power binds tighter than unary");
  expect(string_field(node_field(*unary_power, "operand"), "op") == "**",
         "unary operand is power");

  std::unique_ptr<Expr> unary_multiply = parse_ok("-2 * 3\n");
  expect(unary_multiply->kind == "AstBinary",
         "multiplication stays outside unary minus");
  expect(string_field(*unary_multiply, "op") == "*",
         "unary binds tighter than multiplication");
  expect(node_field(*unary_multiply, "left").kind == "AstUnary",
         "multiplication lhs is unary");

  std::unique_ptr<Expr> not_match = parse_ok("not Int === value\n");
  expect(not_match->kind == "AstUnary", "logical not stays outside match");
  expect(node_field(*not_match, "operand").kind == "AstBinary",
         "comparison binds inside logical not");
  expect(string_field(node_field(*not_match, "operand"), "op") == "===",
         "logical not negates the complete type match");

  std::unique_ptr<Expr> not_and = parse_ok("not ready and enabled\n");
  expect(not_and->kind == "AstBinary" &&
             string_field(*not_and, "op") == "and",
         "and stays outside logical not");
  expect(node_field(*not_and, "left").kind == "AstUnary",
         "logical not binds to the left and operand");

  std::unique_ptr<Expr> xor_expr = parse_ok("x ^ y\n");
  expect(xor_expr->kind == "AstBinary", "xor parses as binary");
  expect(string_field(*xor_expr, "op") == "^", "xor op");

  std::unique_ptr<Expr> and_expr = parse_ok("x & y\n");
  expect(and_expr->kind == "AstBinary", "bit and parses as binary");
  expect(string_field(*and_expr, "op") == "&", "bit and op");

  std::unique_ptr<Expr> or_expr = parse_ok("x | y\n");
  expect(or_expr->kind == "AstBinary", "bit or parses as binary");
  expect(string_field(*or_expr, "op") == "|", "bit or op");

  std::unique_ptr<Expr> bit_precedence = parse_ok("x | y ^ z & w\n");
  expect(bit_precedence->kind == "AstBinary", "bit precedence root");
  expect(string_field(*bit_precedence, "op") == "|",
         "bit or has lowest bitwise precedence");
  expect(node_field(*bit_precedence, "right").kind == "AstBinary",
         "bit or rhs is xor");
  expect(string_field(node_field(*bit_precedence, "right"), "op") == "^",
         "xor binds above or");
  expect(node_field(node_field(*bit_precedence, "right"), "right").kind ==
             "AstBinary",
         "xor rhs is bit and");
  expect(string_field(node_field(node_field(*bit_precedence, "right"), "right"),
                      "op") == "&",
         "bit and binds above xor");

  std::unique_ptr<Expr> shl = parse_ok("x << 5\n");
  expect(shl->kind == "AstBinary", "left shift parses as binary");
  expect(string_field(*shl, "op") == "<<", "left shift op");

  std::unique_ptr<Expr> shr = parse_ok("x >> 5\n");
  expect(shr->kind == "AstBinary", "right shift parses as binary");
  expect(string_field(*shr, "op") == ">>", "right shift op");
}

void test_index_method_names() {
  sputnik::parser::ParseModuleResult module = parse_module_raw(
      "class Indexable:\n"
      "  def [](key): key\n"
      "  def []=(key, value): value\n");
  expect(module.ok(), "index getter and setter methods parse");
  const sputnik::ast::ListField &body = list_field(*module.items[0], "body");
  expect(body.values.size() == 2, "index method count");
  expect(string_field(*body.values[0], "name") == "[]",
         "index getter selector");
  expect(string_field(*body.values[1], "name") == "[]=",
         "index setter selector");
}

void test_comparison_chains() {
  std::unique_ptr<Expr> ascending = parse_ok("a < x <= b\n");
  expect(ascending->kind == "AstCompareChain",
         "ascending comparison chain parses as chain");
  expect(node_field(*ascending, "first").kind == "AstName",
         "chain first operand");
  const sputnik::ast::ListField &ascending_links =
      list_field(*ascending, "links");
  expect(ascending_links.values.size() == 2, "ascending chain link count");
  expect(string_field(*ascending_links.values[0], "op") == "<",
         "ascending first op");
  expect(string_field(*ascending_links.values[1], "op") == "<=",
         "ascending second op");

  std::unique_ptr<Expr> descending = parse_ok("a > x >= b\n");
  expect(descending->kind == "AstCompareChain",
         "descending comparison chain parses as chain");
  const sputnik::ast::ListField &descending_links =
      list_field(*descending, "links");
  expect(descending_links.values.size() == 2, "descending chain link count");
  expect(string_field(*descending_links.values[0], "op") == ">",
         "descending first op");
  expect(string_field(*descending_links.values[1], "op") == ">=",
         "descending second op");

  std::unique_ptr<Expr> mixed = parse_ok("a < x > b\n");
  expect(mixed->kind == "AstBinary",
         "mixed comparison directions stay nested binaries");
  expect(string_field(*mixed, "op") == ">", "mixed outer op");
  expect(node_field(*mixed, "left").kind == "AstBinary", "mixed left binary");
  expect(string_field(node_field(*mixed, "left"), "op") == "<",
         "mixed inner op");
}

void test_bare_call() {
  std::unique_ptr<Expr> expr = parse_ok("puts x + 1\n");
  expect(expr->kind == "AstPostfixChain", "bare call produces postfix chain");
  const sputnik::ast::ListField &tails = list_field(*expr, "tails");
  expect(tails.values.size() == 1, "one bare call tail");
  expect(tails.values[0]->kind == "AstTailCall", "bare call tail kind");
  expect(string_field(*tails.values[0], "call_style") == "bare",
         "bare call style");
  expect(list_field(*tails.values[0], "args").values.size() == 1,
         "one bare arg");
  expect(list_field(*tails.values[0], "args").values[0]->kind == "AstBinary",
         "bare arg parses as expression");

  std::unique_ptr<Expr> same_name = parse_ok("puts 1, x:, y: 2\n");
  const sputnik::ast::ListField &same_name_tails =
      list_field(*same_name, "tails");
  const sputnik::ast::ListField &same_name_args =
      list_field(*same_name_tails.values[0], "args");
  expect(same_name_args.values.size() == 3, "same-name bare arg count");
  expect(same_name_args.values[1]->kind == "AstKeywordArg",
         "same-name bare keyword arg");
  expect(string_field(*same_name_args.values[1], "name") == "x",
         "same-name bare keyword name");
  expect(node_field(*same_name_args.values[1], "value").kind == "AstName",
         "same-name bare keyword value is name read");
  expect(string_field(node_field(*same_name_args.values[1], "value"), "name") ==
             "x",
         "same-name bare keyword value name");

  std::unique_ptr<Expr> array_arg = parse_ok("before [&auth, &audit]\n");
  const sputnik::ast::ListField &array_tails = list_field(*array_arg, "tails");
  expect(array_tails.values.size() == 1 &&
             array_tails.values[0]->kind == "AstTailCall" &&
             string_field(*array_tails.values[0], "call_style") == "bare",
         "spaced bracket starts a bare Array argument");
  const sputnik::ast::ListField &array_args =
      list_field(*array_tails.values[0], "args");
  expect(array_args.values.size() == 1 &&
             array_args.values[0]->kind == "AstListLiteral" &&
             list_field(*array_args.values[0], "elements").values.size() == 2,
         "bare Array argument retains callable references");
}

void test_dot_call_segment() {
  std::unique_ptr<Expr> expr = parse_ok("factory.provider.(1, 2)\n");
  expect(expr->kind == "AstPostfixChain", "dot-call postfix chain");
  const sputnik::ast::ListField &tails = list_field(*expr, "tails");
  expect(tails.values.size() == 2, "dot-call tail count");
  expect(tails.values[0]->kind == "AstTailDotMember", "member tail first");
  expect(string_field(*tails.values[0], "name") == "provider",
         "member tail name");
  expect(tails.values[1]->kind == "AstTailDotCall", "dot-call tail kind");
  expect(list_field(*tails.values[1], "args").values.size() == 2,
         "dot-call argument count");

  std::unique_ptr<Expr> zero = parse_ok("fn.()\n");
  const sputnik::ast::ListField &zero_tails = list_field(*zero, "tails");
  expect(zero_tails.values.size() == 1, "zero-arg dot-call tail count");
  expect(zero_tails.values[0]->kind == "AstTailDotCall",
         "zero-arg dot-call tail kind");
  expect(list_field(*zero_tails.values[0], "args").values.empty(),
         "zero-arg dot-call has no args");

  std::unique_ptr<Expr> safe = parse_ok("fn.?.(1)\n");
  const sputnik::ast::ListField &safe_tails = list_field(*safe, "tails");
  expect(safe_tails.values[0]->kind == "AstTailSafeCall",
         "safe dot-call tail kind");

  sputnik::parser::ParseResult orphan = parse_raw(".()\n");
  expect(has_diagnostic(orphan, "AMB_DOT_CALL_TARGET"),
         "dot-call without target diagnostic");
}

void test_callable_references() {
  std::unique_ptr<Expr> binding = parse_ok("&handler\n");
  expect(binding->kind == "AstCallableRef", "binding callable ref node");
  expect(string_field(*binding, "ref_kind") == "binding",
         "binding callable ref kind");
  expect(node_field(*binding, "target").kind == "AstName" &&
             string_field(node_field(*binding, "target"), "name") ==
                 "handler",
         "binding callable ref target");

  std::unique_ptr<Expr> class_side = parse_ok("&Admin.User.build\n");
  expect(class_side->kind == "AstCallableRef",
         "class-side callable ref node");
  expect(string_field(*class_side, "ref_kind") == "class_side" &&
             string_field(*class_side, "selector") == "build",
         "class-side callable ref metadata");
  expect(node_field(*class_side, "receiver").kind == "AstPostfixChain",
         "qualified class-side callable receiver");

  std::unique_ptr<Expr> instance = parse_ok("&User#show\n");
  expect(instance->kind == "AstCallableRef",
         "unbound instance callable ref node");
  expect(string_field(*instance, "ref_kind") == "unbound_instance" &&
             string_field(*instance, "selector") == "show",
         "unbound instance callable ref metadata");
  const Expr &closure = node_field(*instance, "closure");
  const sputnik::ast::ListField &params = list_field(closure, "params");
  expect(params.values.size() == 2 &&
             string_field(*params.values[1], "param_kind") == "rest",
         "unbound callable forwards surplus arguments through rest param");

  sputnik::parser::ParseResult called = parse_raw("&handler()\n");
  expect(has_diagnostic(called, "AMB_CALLABLE_REF_TARGET"),
         "callable ref rejects an immediate call target");

  sputnik::parser::ParseResult orphan_hash = parse_raw("foo#bar\n");
  expect(!orphan_hash.ok(),
         "hash separator is rejected outside an unbound callable reference");
}

void test_safe_nav_and_index() {
  std::unique_ptr<Expr> expr = parse_ok("obj.?.items[0].?.name\n");
  expect(expr->kind == "AstPostfixChain", "safe nav postfix chain");
  const sputnik::ast::ListField &tails = list_field(*expr, "tails");
  expect(tails.values.size() == 3, "safe nav tail count");
  expect(tails.values[0]->kind == "AstTailSafeMember", "safe member tail");
  expect(string_field(*tails.values[0], "name") == "items", "safe member name");
  expect(tails.values[1]->kind == "AstTailIndex", "index tail");
  expect(tails.values[2]->kind == "AstTailSafeMember",
         "second safe member tail");
  expect(string_field(*tails.values[2], "name") == "name", "safe member name");
}

void test_optional_bracket_access() {
  std::unique_ptr<Expr> expr = parse_ok("xs[?i]\n");
  expect(expr->kind == "AstPostfixChain", "optional index postfix chain");
  const sputnik::ast::ListField &tails = list_field(*expr, "tails");
  expect(tails.values.size() == 1, "optional index tail count");
  expect(tails.values[0]->kind == "AstTailIndex", "optional index tail kind");
  expect(bool_field(*tails.values[0], "optional"), "optional index marker");
  expect(node_field(*tails.values[0], "index_expr").kind == "AstName",
         "optional index expression");

  std::unique_ptr<Expr> negative = parse_ok("xs[?-1]\n");
  const sputnik::ast::ListField &negative_tails = list_field(*negative, "tails");
  expect(bool_field(*negative_tails.values[0], "optional"),
         "optional negative index marker");

  sputnik::parser::ParseResult assignment = parse_raw("xs[?i] = 1\n");
  expect(has_diagnostic(assignment, "E_OPTIONAL_BRACKET_ASSIGNMENT"),
         "optional index assignment diagnostic");

  sputnik::parser::ParseModuleResult module_assignment =
      parse_module_raw("xs[?i] = 1\n");
  expect(has_diagnostic(module_assignment, "E_OPTIONAL_BRACKET_ASSIGNMENT"),
         "optional index assignment module diagnostic");

  auto multiple = parse_ok("xs[0, 1..2, ?i]\n");
  const auto &multi_tail = *list_field(*multiple, "tails").values[0];
  const auto &indices = list_field(multi_tail, "indices").values;
  expect(indices.size() == 3 && indices.back()->kind == "AstIndexElement" &&
             bool_field(*indices.back(), "optional"),
         "optional marker applies to one item of a multi-index");
  expect(!parse_module_raw("xs[0, ?i] = 1\n").ok(),
         "optional multi-index assignment is rejected");
  expect(parse_module_raw("xs[0, 1] = 2\n").ok(),
         "strict multi-index assignment is parsed as an assignment");
}

void test_inline_block_chain_boundary() {
  std::unique_ptr<Expr> expr =
      parse_ok("numbers.map: _1.email.downcase() .uniq()\n");
  expect(expr->kind == "AstPostfixChain", "inline block postfix chain");
  const sputnik::ast::ListField &tails = list_field(*expr, "tails");
  expect(tails.values.size() == 4, "inline chain tail count");
  expect(tails.values[0]->kind == "AstTailDotMember", "map member tail");
  expect(string_field(*tails.values[0], "name") == "map", "map method name");
  expect(tails.values[1]->kind == "AstTailBlockSuffix", "map block tail");
  expect(node_field(*tails.values[1], "block").kind == "AstBlock", "map block");
  expect(tails.values[2]->kind == "AstTailDotMember", "uniq member tail");
  expect(string_field(*tails.values[2], "name") == "uniq", "uniq method name");
  expect(bool_field(*tails.values[2], "chain_boundary"),
         "uniq continues outer chain");
  expect(tails.values[3]->kind == "AstTailCall", "uniq call tail");
}

void test_it_placeholder_aliases() {
  std::unique_ptr<Expr> expr =
      parse_ok("numbers.reduce 0: $it + $it1 + $it2\n");
  std::vector<std::string> names;
  collect_placeholder_names(*expr, &names);
  expect(names == std::vector<std::string>({"_1", "_1", "_2"}),
         "$it aliases normalize to numbered placeholder names");
}

void test_indented_block_suffix_body() {
  std::unique_ptr<Expr> expr =
      parse_ok("numbers.map |x|:\n"
               "  doubled = x * 2\n"
               "  doubled + 1\n");
  expect(expr->kind == "AstPostfixChain", "indented block postfix chain");
  const sputnik::ast::ListField &tails = list_field(*expr, "tails");
  expect(tails.values.size() == 2, "indented block chain tail count");
  expect(tails.values[1]->kind == "AstTailBlockSuffix",
         "indented block suffix tail");

  const Expr &block = node_field(*tails.values[1], "block");
  expect(block.kind == "AstBlock", "indented suffix block");
  const sputnik::ast::ListField &params = list_field(block, "params");
  expect(params.values.size() == 1, "indented block param count");
  expect(string_field(*params.values[0], "pattern") == "x",
         "indented block param pattern");

  const sputnik::ast::ListField &body = list_field(block, "body");
  expect(body.values.size() == 2, "indented block body statement count");
  expect(body.values[0]->kind == "AstExprStmt",
         "indented block first statement");
  expect(node_field(*body.values[0], "expr").kind == "AstAssign",
         "indented block assignment preserved");
  expect(body.values[1]->kind == "AstExprStmt",
         "indented block second statement");
  expect(node_field(*body.values[1], "expr").kind == "AstBinary",
         "indented block result expression preserved");
}

void test_indented_postfix_continuation() {
  sputnik::parser::ParseModuleResult result =
      parse_module_raw("[1, 2]\n"
                       "  .each _1 * 2\n");
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 1, "continued postfix item count");
  const Expr &stmt = *result.items[0];
  expect(stmt.kind == "AstExprStmt", "continued postfix statement");
  const Expr &expr = node_field(stmt, "expr");
  expect(expr.kind == "AstPostfixChain", "continued postfix chain");
  const sputnik::ast::ListField &tails = list_field(expr, "tails");
  expect(tails.values.size() == 2, "continued postfix tail count");
  expect(tails.values[0]->kind == "AstTailDotMember", "continued member");
  expect(string_field(*tails.values[0], "name") == "each",
         "continued member name");
  expect(tails.values[1]->kind == "AstTailCall", "continued bare call");
}

void test_call_arguments_do_not_cross_statement_lines() {
  for (const std::string &result : {"(2, 3)", "finish 2", "[2, 3]",
                                   "{value: 2}", "(a, b) = pair"}) {
    auto parsed = parse_module_raw("def example():\n"
                                   "  values.each:\n"
                                   "    1\n"
                                   "  " + result + "\n");
    expect(parsed.ok(), "expression after block parses: " + result);
    const auto &body = list_field(*parsed.items[0], "body");
    expect(body.values.size() == 2,
           "expression after block is a separate statement: " + result);
    const auto &tails = list_field(node_field(*body.values[0], "expr"), "tails");
    expect(tails.values.size() == 2 &&
               tails.values.back()->kind == "AstTailBlockSuffix",
           "following expression is not attached as call arguments");
  }

  auto plain = parse_module_raw("def example():\n"
                                "  database.bind!(1, 2).or_raise\n"
                                "  (database, 42)\n");
  expect(plain.ok(), "tuple after nullary method parses");
  const auto &plain_body = list_field(*plain.items[0], "body");
  expect(plain_body.values.size() == 2 &&
             node_field(*plain_body.values[1], "expr").kind == "AstTupleLiteral",
         "tuple after nullary method remains an implicit return");

  expect(!parse_raw("(invoke\n  argument)\n").ok(),
         "delimiters do not allow a bare argument on a new physical line");
  expect(!parse_raw("(invoke\n  (argument))\n").ok(),
         "delimiters do not allow a call opener on a new physical line");
  expect(!parse_raw("(invoke key:\n  value)\n").ok(),
         "bare keyword values cannot start on another line");
  auto tuple = parse_ok("(invoke first,\n second)\n");
  expect(tuple->kind == "AstTupleLiteral" &&
             list_field(*tuple, "elements").values.size() == 2,
         "newline comma belongs to the outer tuple, not bare call arguments");
  expect(parse_raw("invoke(\n  argument,\n  other\n)\n").ok(),
         "parenthesized argument lists remain multiline");

  auto continued = parse_module_raw("def example():\n"
                                    "  values.map:\n"
                                    "    1\n"
                                    "  .first\n");
  expect(continued.ok() &&
             list_field(*continued.items[0], "body").values.size() == 1,
         "explicit dot continues a call after a block");
}

void test_indented_boolean_continuation() {
  sputnik::parser::ParseModuleResult result =
      parse_module_raw("valid = first\n"
                       "  and second\n"
                       "  or third\n"
                       "next = 1\n");
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 2, "continued boolean item count");
  const Expr &assign = node_field(*result.items[0], "expr");
  expect(assign.kind == "AstAssign", "continued boolean assignment");
  const Expr &boolean = node_field(assign, "right");
  expect(boolean.kind == "AstBinary", "continued boolean expression");
  expect(string_field(boolean, "op") == "or", "continued boolean outer op");
  expect(string_field(node_field(boolean, "left"), "op") == "and",
         "continued boolean preserves precedence");
  expect(node_field(*result.items[1], "expr").kind == "AstAssign",
         "continued boolean closes before next statement");
}

void test_module_stray_indent_progresses() {
  sputnik::parser::ParseModuleResult result = parse_module_raw("value\n"
                                                             "  stray\n");
  expect(!result.ok(), "stray top-level indent is rejected");
  expect(!result.diagnostics.empty(), "stray indent emits diagnostic");
}

void test_unicode_names() {
  std::unique_ptr<Expr> expr = parse_ok("коэффициент = α + β2\n");
  expect(expr->kind == "AstAssign", "unicode assignment parses");
  expect(string_field(node_field(*expr, "left"), "name") == "коэффициент",
         "unicode local name");
  expect(node_field(*expr, "right").kind == "AstBinary",
         "unicode operands parse in binary expression");

  std::unique_ptr<Expr> call = parse_ok("частица.скорость!()\n");
  expect(call->kind == "AstPostfixChain", "unicode method call parses");
  const sputnik::ast::ListField &tails = list_field(*call, "tails");
  expect(tails.values.size() == 2, "unicode method tail count");
  expect(string_field(*tails.values[0], "name") == "скорость!",
         "unicode method name");
}

void test_range_precedence() {
  std::unique_ptr<Expr> expr = parse_ok("a == b..c + 1\n");
  expect(expr->kind == "AstBinary", "range comparison top binary");
  expect(string_field(*expr, "op") == "==", "comparison remains outer op");
  const Expr &right = node_field(*expr, "right");
  expect(right.kind == "AstBinary", "comparison rhs is range");
  expect(string_field(right, "op") == "..", "range op");
  expect(node_field(right, "right").kind == "AstBinary",
         "range rhs keeps additive expression");
  expect(string_field(node_field(right, "right"), "op") == "+",
         "range rhs addition op");
}

void test_v20_4_range_surface() {
  std::unique_ptr<Expr> exclusive = parse_ok("1...5:2\n");
  expect(exclusive->kind == "AstBinary", "exclusive range parses");
  expect(string_field(*exclusive, "op") == "...", "exclusive range op");
  expect(!bool_field(*exclusive, "inclusive_end"),
         "exclusive range is not inclusive");
  expect(node_field(*exclusive, "step").kind == "AstLiteral",
         "exclusive range step parses");

  std::unique_ptr<Expr> open = parse_ok("1..:2\n");
  expect(open->kind == "AstBinary", "open-ended stepped range parses");
  expect(bool_field(*open, "open_ended"), "open-ended range flag");
  expect(string_field(node_field(*open, "right"), "token") == "KEYWORD_NULL",
         "open-ended range carries null finish");

  sputnik::parser::ParseResult float_range = parse_raw("1.0..5.0\n");
  expect(has_diagnostic(float_range, "E_RANGE_FLOAT_STEP_REQUIRED"),
         "float range without step diagnostic");

  sputnik::parser::ParseResult exclusive_open = parse_raw("1...:2\n");
  expect(has_diagnostic(exclusive_open, "E_RANGE_EXCLUSIVE_OPEN_ENDED"),
         "exclusive open-ended range diagnostic");
}

void test_collection_literals() {
  std::unique_ptr<Expr> list = parse_ok("[1, :ok]\n");
  expect(list->kind == "AstListLiteral", "list literal parses");
  expect(list_field(*list, "elements").values.size() == 2,
         "list literal element count");
  expect(list_field(*list, "elements").values[1]->kind == "AstLiteral",
         "symbol element parses as literal");
  expect(string_field(*list_field(*list, "elements").values[1], "token") ==
             "SYMBOL",
         "symbol literal token");

  std::unique_ptr<Expr> tuple = parse_ok("(1, 2,)\n");
  expect(tuple->kind == "AstTupleLiteral", "tuple literal parses");
  expect(list_field(*tuple, "elements").values.size() == 2,
         "tuple literal element count");

  std::unique_ptr<Expr> group = parse_ok("(1 + 2)\n");
  expect(group->kind == "AstGroup", "single parenthesized expression groups");

  std::unique_ptr<Expr> set = parse_ok("{1, :ok,}\n");
  expect(set->kind == "AstSetLiteral", "set literal parses");
  expect(list_field(*set, "elements").values.size() == 2,
         "set literal element count");
  std::unique_ptr<Expr> single_set = parse_ok("{1}\n");
  expect(single_set->kind == "AstSetLiteral",
         "single element set does not require comma");
  expect(list_field(*single_set, "elements").values.size() == 1,
         "single element set count");

  std::unique_ptr<Expr> map = parse_ok("{id: 1, \"name\": :ok, :kind: 3}\n");
  expect(map->kind == "AstMapLiteral", "map literal parses");
  const sputnik::ast::ListField &entries = list_field(*map, "entries");
  expect(entries.values.size() == 3, "map literal entry count");
  expect(string_field(*entries.values[0], "key_kind") == "symbol",
         "identifier key is symbol key");
  expect(string_field(*entries.values[0], "key") == "id",
         "identifier key text");
  expect(string_field(*entries.values[1], "key_kind") == "string",
         "string key is preserved");
  expect(node_field(*entries.values[1], "key_expr").kind == "AstStringLiteral",
         "string key is expression key");
  expect(string_field(*entries.values[2], "key") == "kind",
         "explicit symbol key text");

  std::unique_ptr<Expr> same_name_map = parse_ok("{a: 1, x:}\n");
  const sputnik::ast::ListField &same_name_entries =
      list_field(*same_name_map, "entries");
  expect(same_name_entries.values.size() == 2,
         "same-name map entry count");
  expect(string_field(*same_name_entries.values[1], "key") == "x",
         "same-name map key text");
  expect(node_field(*same_name_entries.values[1], "value").kind == "AstName",
         "same-name map value is name read");
  expect(string_field(node_field(*same_name_entries.values[1], "value"),
                      "name") == "x",
         "same-name map value name");

  std::unique_ptr<Expr> expr_key_map =
      parse_ok("{1: :int, (name): value, [1, 2]: :pair}\n");
  expect(expr_key_map->kind == "AstMapLiteral",
         "expression-key map literal parses");
  const sputnik::ast::ListField &expr_entries =
      list_field(*expr_key_map, "entries");
  expect(expr_entries.values.size() == 3,
         "expression-key map entry count");
  expect(string_field(*expr_entries.values[0], "key_kind") == "expression",
         "integer key is expression key");
  expect(node_field(*expr_entries.values[1], "key_expr").kind == "AstGroup",
         "parenthesized map key preserves expression");
  expect(node_field(*expr_entries.values[2], "key_expr").kind ==
             "AstListLiteral",
         "list map key preserves expression");

  std::unique_ptr<Expr> typed_map = parse_ok("Map{\"x\": 1}\n");
  expect(typed_map->kind == "AstMapLiteral", "Map{} parses as map literal");
  expect(string_field(*typed_map, "collection_type") == "Map",
         "Map{} collection type is preserved");
  std::unique_ptr<Expr> typed_set = parse_ok("Set{1, 2}\n");
  expect(typed_set->kind == "AstSetLiteral", "Set{} parses as set literal");
  expect(string_field(*typed_set, "collection_type") == "Set",
         "Set{} collection type is preserved");
}

void test_v20_7_spread_surface() {
  std::unique_ptr<Expr> call =
      parse_ok("fn(1, *args, mode: :fast, **opts)\n");
  expect(call->kind == "AstPostfixChain", "spread call parses");
  const sputnik::ast::ListField &call_tails = list_field(*call, "tails");
  const sputnik::ast::ListField &args = list_field(*call_tails.values[0], "args");
  expect(args.values.size() == 4, "spread call arg count");
  expect(args.values[1]->kind == "AstSpreadArg", "positional spread arg");
  expect(args.values[2]->kind == "AstKeywordArg", "ordinary keyword arg");
  expect(args.values[3]->kind == "AstKeywordSpreadArg",
         "keyword spread arg");

  std::unique_ptr<Expr> same_name_call = parse_ok("fn(1, x:, y: 2)\n");
  const sputnik::ast::ListField &same_name_call_tails =
      list_field(*same_name_call, "tails");
  const sputnik::ast::ListField &same_name_call_args =
      list_field(*same_name_call_tails.values[0], "args");
  expect(same_name_call_args.values.size() == 3,
         "same-name paren call arg count");
  expect(same_name_call_args.values[1]->kind == "AstKeywordArg",
         "same-name paren keyword arg");
  expect(string_field(*same_name_call_args.values[1], "name") == "x",
         "same-name paren keyword name");
  expect(node_field(*same_name_call_args.values[1], "value").kind ==
             "AstName",
         "same-name paren keyword value is name read");

  std::unique_ptr<Expr> list =
      parse_ok("[1, *items if include_items?, 9]\n");
  const sputnik::ast::ListField &list_elements = list_field(*list, "elements");
  expect(list_elements.values[1]->kind == "AstArraySpread",
         "array spread element");
  expect(node_field(*list_elements.values[1], "condition").kind ==
             "AstCollectionCondition",
         "array spread condition");

  std::unique_ptr<Expr> set = parse_ok("{1, *items}\n");
  const sputnik::ast::ListField &set_elements = list_field(*set, "elements");
  expect(set_elements.values[1]->kind == "AstSetSpread",
         "set spread element");

  std::unique_ptr<Expr> map = parse_ok("{a: 1, **other, b: 2}\n");
  const sputnik::ast::ListField &entries = list_field(*map, "entries");
  expect(entries.values.size() == 3, "map spread entry count");
  expect(entries.values[1]->kind == "AstMapSpread", "map spread entry");

  sputnik::parser::ParseResult stray_spread = parse_raw("*items\n");
  expect(has_diagnostic(stray_spread, "E_SPREAD_POSITION"),
         "stray positional spread diagnostic");
  sputnik::parser::ParseResult kw_after_spread =
      parse_raw("fn(**opts, mode: :fast)\n");
  expect(has_diagnostic(kw_after_spread, "E_ARGUMENT_ORDER"),
         "keyword after keyword spread order diagnostic");
}

void test_inline_conditional_expression() {
  std::unique_ptr<Expr> expr = parse_ok("if ready? then :ready else :idle\n");
  expect(expr->kind == "AstInlineIfExpr", "inline if expression parses");
  expect(string_field(*expr, "form") == "inline", "inline if form preserved");
  expect(node_field(*expr, "condition").kind == "AstName",
         "inline if condition");
  expect(string_field(node_field(*expr, "condition"), "name") == "ready?",
         "question-mark method name stays intact");
  expect(node_field(*expr, "consequent").kind == "AstLiteral",
         "inline if consequent");
  expect(node_field(*expr, "alternative").kind == "AstLiteral",
         "inline if alternative");

  std::unique_ptr<Expr> nested =
      parse_ok("if if a then b else c then d else e\n");
  expect(nested->kind == "AstInlineIfExpr", "nested inline if parses");
  expect(node_field(*nested, "condition").kind == "AstInlineIfExpr",
         "nested inline if condition preserved");
}

void test_conditional_collection_elements() {
  std::unique_ptr<Expr> list =
      parse_ok("[1, 2 if include_two?, 3 unless skip_three?]\n");
  expect(list->kind == "AstListLiteral", "conditional list parses");
  const sputnik::ast::ListField &list_elements = list_field(*list, "elements");
  expect(list_elements.values.size() == 3, "conditional list element count");
  expect(list_elements.values[1]->kind == "AstArrayElement",
         "conditional list element wraps value");
  expect(string_field(node_field(*list_elements.values[1], "condition"),
                      "kind") == "if",
         "list condition kind");
  expect(node_field(*list_elements.values[1], "expr").kind == "AstLiteral",
         "list conditional element value");
  expect(list_elements.values[2]->kind == "AstArrayElement",
         "unless list element wraps value");
  expect(string_field(node_field(*list_elements.values[2], "condition"),
                      "kind") == "unless",
         "list unless condition kind");

  std::unique_ptr<Expr> set = parse_ok("{:read, :write if can_write?}\n");
  expect(set->kind == "AstSetLiteral", "conditional set parses");
  const sputnik::ast::ListField &set_elements = list_field(*set, "elements");
  expect(set_elements.values[1]->kind == "AstSetElement",
         "conditional set element wraps value");

  std::unique_ptr<Expr> map =
      parse_ok("{a: 1, b: 2 if x == 3, c: 3 unless disabled?}\n");
  expect(map->kind == "AstMapLiteral", "conditional map parses");
  const sputnik::ast::ListField &entries = list_field(*map, "entries");
  expect(entries.values.size() == 3, "conditional map entry count");
  expect(node_field(*entries.values[1], "condition").kind ==
             "AstCollectionCondition",
         "map condition node preserved");
  expect(string_field(node_field(*entries.values[2], "condition"), "kind") ==
             "unless",
         "map unless condition kind");
}

void test_conditional_chain_segments() {
  for (const std::string &source : {
           "items\n  .select(1).reverse() if enabled?\n  .take(2) unless skip?\n",
           "items .select(1).reverse() if enabled? .take(2) unless skip?\n",
           "(items\n  .select(1).reverse() if enabled?\n  .take(2) unless skip?)\n"}) {
    auto expr = parse_ok(source);
    const Expr &chain = expr->kind == "AstGroup" ? node_field(*expr, "expr")
                                                : *expr;
    const auto &tails = list_field(chain, "tails");
    expect(tails.values.size() == 6, "guarded segments retain all call tails");
    expect(string_field(*tails.values[0], "guard_tail_count") == "4",
           "adjacent calls form one conditional segment");
    expect(string_field(node_field(*tails.values[0], "condition"), "kind") == "if",
           "first segment if preserved");
    expect(string_field(*tails.values[4], "guard_tail_count") == "2",
           "next segment is independently guarded");
    expect(string_field(node_field(*tails.values[4], "condition"), "kind") == "unless",
           "second segment unless preserved");
  }

  for (const std::string &source : {
           "items .map if enabled? |x|: x * 2 .uniq()\n",
           "(items .map if enabled? |x|: x * 2 .uniq())\n",
           "items\n  .map if enabled? |x|:\n    x * 2\n  .uniq()\n",
           "items .map() if enabled? |x|: x * 2 .uniq()\n",
           "items .map if enabled?: $it * 2 .uniq()\n"}) {
    auto expr = parse_ok(source);
    const Expr &chain = expr->kind == "AstGroup" ? node_field(*expr, "expr")
                                                : *expr;
    const auto &tails = list_field(chain, "tails");
    const std::size_t block_index = tails.values.size() - 3;
    expect(tails.values[block_index]->kind == "AstTailBlockSuffix",
           "guard precedes the call's block");
    expect(string_field(*tails.values[0], "guard_tail_count") ==
               std::to_string(block_index + 1),
           "guard includes block but excludes next call");
    expect(node_field(node_field(*tails.values[0], "condition"), "expr").kind == "AstName",
           "block never attaches to condition");
  }

  auto predicate = parse_ok(
      "items .take(2) if params[:id].present? and (flags .any?) .reverse()\n");
  const auto &tails = list_field(*predicate, "tails");
  expect(tails.values.size() == 4, "predicate chain does not swallow continuation");
  expect(node_field(node_field(*tails.values[0], "condition"), "expr").kind == "AstBinary",
         "compound predicate retains nested expression");
  expect(parse_module_raw("if (items .any? if enabled?): 1\n").ok(),
         "grouped guarded values work in control headers");
  parse_ok("items .take(2) if flags[keys .first() if enabled?] .size()\n");

  auto old = parse_module_raw("items.map().uniq() if enabled?\n");
  expect(old.ok() && old.items[0]->kind == "AstIf",
         "ordinary postfix condition still guards the entire statement");
  auto assignment = parse_module_raw("result = items .take(2) if enabled?\n");
  expect(assignment.ok() && assignment.items[0]->kind == "AstExprStmt" &&
             node_field(*assignment.items[0], "expr").kind == "AstAssign",
         "guarded chain remains a value inside unconditional assignment");

  auto map = parse_ok("{a: items .take(2) if enabled?, b: (items .take(2) if enabled?)}\n");
  const auto &entries = list_field(*map, "entries");
  expect(node_field(*entries.values[0], "condition").kind == "AstCollectionCondition",
         "map entry condition keeps precedence over chain condition");
  const Expr &nested = node_field(node_field(*entries.values[1], "value"), "expr");
  expect(node_field(*list_field(nested, "tails").values[0], "condition").kind == "AstChainCondition",
         "parentheses allow guarded chain as a map value");

  expect(has_diagnostic(parse_raw("items .map if |x|: x\n"),
                        "AMB_CHAIN_GUARD_CONDITION"), "missing guard diagnostic");
  expect(has_diagnostic(parse_raw("items .take(2) if true unless false\n"),
                        "AMB_CHAIN_GUARD_DUPLICATE"), "duplicate guard diagnostic");
  expect(has_diagnostic(parse_raw("items .map |x|: x if true\n"),
                        "AMB_CHAIN_GUARD_POSITION"), "guard must precede block");
  for (const std::string &source : {"obj .value += 1 if enabled?\n",
                                    "obj .value < 3 if enabled?\n"}) {
    const auto stmt = parse_module_raw(source);
    expect(stmt.ok() && stmt.items[0]->kind == "AstIf",
           "infix expression ends the guardable chain segment");
  }
}

void test_string_literal_surface() {
  std::unique_ptr<Expr> plain = parse_ok("\"plain\"\n");
  expect(plain->kind == "AstStringLiteral", "plain double string AST kind");
  expect(!bool_field(*plain, "interpolation"), "plain string flag");
  const sputnik::ast::ListField &plain_parts = list_field(*plain, "parts");
  expect(plain_parts.values.size() == 1, "plain string part count");
  expect(plain_parts.values[0]->kind == "AstStringText",
         "plain string text part");
  expect(string_field(*plain_parts.values[0], "value") == "plain",
         "plain string text preserved");

  std::unique_ptr<Expr> escaped = parse_ok("\"\\#{literal}\"\n");
  expect(escaped->kind == "AstStringLiteral", "escaped interpolation AST kind");
  expect(!bool_field(*escaped, "interpolation"),
         "escaped interpolation marker stays literal");
  const sputnik::ast::ListField &escaped_parts = list_field(*escaped, "parts");
  expect(escaped_parts.values.size() == 2, "escaped marker part count");
  expect(escaped_parts.values[0]->kind == "AstStringEscape",
         "escaped hash part kind");
  expect(string_field(*escaped_parts.values[0], "value") == "#",
         "escaped hash value");

  std::unique_ptr<Expr> interp =
      parse_ok("\"hello #{name} #{if ok then \"yes\" else \"no\"}\"\n");
  expect(interp->kind == "AstStringLiteral", "interpolated string AST kind");
  expect(bool_field(*interp, "interpolation"), "interpolation flag");
  const sputnik::ast::ListField &parts = list_field(*interp, "parts");
  expect(parts.values.size() == 4, "interpolated string part count");
  expect(parts.values[1]->kind == "AstStringExpr", "first expr part");
  expect(node_field(*parts.values[1], "expr").kind == "AstName",
         "interpolation expression span parses as name");
  expect(parts.values[2]->kind == "AstStringText" &&
             string_field(*parts.values[2], "value") == " ",
         "text between interpolation expressions is preserved");
  expect(parts.values[3]->kind == "AstStringExpr", "second expr part");
  expect(node_field(*parts.values[3], "expr").kind == "AstInlineIfExpr",
         "inline conditional expression inside interpolation parses");

  sputnik::parser::ParseResult empty = parse_raw("\"#{}\"\n");
  expect(has_diagnostic(empty, "AMB_STRING_INTERP_EMPTY"),
         "empty interpolation diagnostic");
}

void test_inline_conditional_diagnostics() {
  sputnik::parser::ParseResult ternary = parse_raw("cond ? a : b\n");
  expect(has_diagnostic(ternary, "AMB-SYN-INLINE-TERNARY-CSTYLE"),
         "C-style ternary diagnostic");

  sputnik::parser::ParseResult missing_else = parse_raw("if cond then a\n");
  expect(has_diagnostic(missing_else, "AMB-SYN-INLINE-IF-MISSING-ELSE"),
         "inline if missing else diagnostic");

  sputnik::parser::ParseResult missing_value = parse_raw("[if cond,]\n");
  expect(has_diagnostic(missing_value,
                        "AMB-SYN-CONDITIONAL-ELEMENT-MISSING-VALUE"),
         "conditional element missing value diagnostic");
}

void test_clause_def_forms() {
  const std::string source = "def area(shape):\n"
                             "  when Point(x, y):\n"
                             "    x * y\n"
                             "  when Rect(w:, h:):\n"
                             "    w * h\n"
                             "  else:\n"
                             "    0\n"
                             "\n"
                             "def fact(0): 1\n"
                             "def fact(n) if n > 0: n * fact(n - 1)\n";

  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }
  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseModuleResult result = parser.parse_module_unit();
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 2, "clause module item count");
  expect(result.items[0]->kind == "AstClauseDef", "canonical clause def kind");
  expect(result.items[1]->kind == "AstClauseDef",
         "many-def sugar lowers to clause def");

  const Expr &area = *result.items[0];
  const Expr &area_signature = node_field(area, "base_signature");
  expect(list_field(area_signature, "params").values.size() == 1,
         "area base signature arity");
  const sputnik::ast::ListField &area_clauses = list_field(area, "clauses");
  expect(area_clauses.values.size() == 2, "area clause count");
  expect(string_field(*area_clauses.values[0], "pattern") == "Point(x, y)",
         "head pattern preserved");
  expect(string_field(*area_clauses.values[1], "pattern") == "Rect(w:, h:)",
         "keyword head pattern preserved");
  expect(list_field(area, "else_body").values.size() == 1, "area else body");

  const Expr &fact = *result.items[1];
  const Expr &fact_signature = node_field(fact, "base_signature");
  expect(list_field(fact_signature, "params").values.size() == 1,
         "fact synthetic signature arity");
  expect(string_field(*list_field(fact_signature, "params").values[0],
                      "local_name") == "__arg0",
         "fact synthetic local name");
  const sputnik::ast::ListField &fact_clauses = list_field(fact, "clauses");
  expect(fact_clauses.values.size() == 2, "fact clauses merged");
  expect(string_field(*fact_clauses.values[0], "pattern") == "0",
         "literal pattern preserved");
  expect(string_field(*fact_clauses.values[1], "pattern") == "n",
         "identifier pattern preserved");
  expect(node_field(*fact_clauses.values[1], "guard_expr").kind == "AstBinary",
         "guard expression preserved");
}

void test_effect_row_signature() {
  const std::string source = "def fetch(id as UserId) -> User !{net, async}:\n"
                             "  id\n"
                             "def pure(id) !{}:\n"
                             "  id\n";

  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }
  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseModuleResult result = parser.parse_module_unit();
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 2, "effect row item count");
  const Expr &fetch_signature = node_field(*result.items[0], "signature");
  expect(string_field(fetch_signature, "return_type_expr") == "User",
         "return type stops before effect row");
  expect(bool_field(fetch_signature, "has_effect_row"), "effect row flag");
  expect(string_field(fetch_signature, "effect_row_expr") == "!{net, async}",
         "effect row text preserved");
  const Expr &pure_signature = node_field(*result.items[1], "signature");
  expect(bool_field(pure_signature, "has_effect_row"), "pure effect row flag");
  expect(string_field(pure_signature, "effect_row_expr") == "!{}",
         "pure effect row preserved");
}

void test_pattern_assignment_and_block_param_patterns() {
  const std::string source = "def transform(xs):\n"
                             "  xs.map |[head, *tail], {scale: σ}|: head\n"
                             "  [α, *ω] = xs\n";

  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }
  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseModuleResult result = parser.parse_module_unit();
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 1, "pattern module item count");
  const Expr &def = *result.items[0];
  expect(def.kind == "AstDefStmt", "pattern forms stay inside def body");
  const sputnik::ast::ListField &body = list_field(def, "body");
  expect(body.values.size() == 2, "pattern body item count");

  const Expr &map_stmt = *body.values[0];
  const Expr &map_expr = node_field(map_stmt, "expr");
  expect(map_expr.kind == "AstPostfixChain",
         "block pattern uses postfix chain");
  const sputnik::ast::ListField &tails = list_field(map_expr, "tails");
  expect(tails.values.size() == 2, "block pattern chain tail count");
  expect(tails.values[1]->kind == "AstTailBlockSuffix", "block suffix tail");
  const Expr &block = node_field(*tails.values[1], "block");
  const sputnik::ast::ListField &params = list_field(block, "params");
  expect(params.values.size() == 2, "block pattern param count");
  expect(string_field(*params.values[0], "pattern") == "[head, *tail]",
         "first block param pattern text");
  expect(string_field(*params.values[1], "pattern") == "{scale:σ}",
         "second block param pattern text");

  const Expr &assign_expr = *body.values[1];
  expect(assign_expr.kind == "AstPatternAssign", "pattern assignment node");
  expect(string_field(assign_expr, "pattern") == "[α, *ω]",
         "pattern assignment text preserved");
  expect(node_field(assign_expr, "right").kind == "AstName",
         "pattern assignment rhs preserved");
}

void test_relative_import_forms() {
  const auto parsed = parse_module_raw(
      "import \"../backend/models\" as models\n"
      "from '../backend/models.s' import Account, Project as NotebookProject\n"
      "import \"./unicode/модель\"\n");
  expect(parsed.ok() && parsed.items.size() == 3, "relative import forms parse");
  expect(string_field(*parsed.items[0], "relative_path") == "../backend/models",
         "relative import retains its literal source path");
  expect(string_field(*parsed.items[0], "alias") == "models", "relative namespace alias");
  const auto &names = list_field(*parsed.items[1], "names");
  expect(names.values.size() == 2 && string_field(*names.values[1], "local_name") == "NotebookProject",
         "relative from-import aliases use the ordinary grammar");
  for (const auto &source : {"import \"../#{name}\" as m\n", "import \"/absolute/module\" as m\n",
                            "from \"plain/module\" import Item\n", "import \"../bad\\npath\" as m\n"})
    expect(!parse_module_raw(source).ok(), "non-static or non-relative import paths are rejected");
}

void test_module_forms() {
  const std::string source = "package physics.core\n"
                             "import math.constants as consts\n"
                             "from lab.units import Meter as Метр, Second\n"
                             "export Particle, Метр\n"
                             "\n"
                             "mixin Timestamped:\n"
                             "  def touch!()\n"
                             "\n"
                             "class Particle < Entity:\n"
                             "  include Timestamped\n"
                             "  extend Serializable\n"
                             "  class_method def find(id):\n"
                             "    id\n"
                             "  def init(@масса, α = 1)\n";

  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }
  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseModuleResult result = parser.parse_module_unit();
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.module_name == "physics.core", "package module name");
  expect(result.items.size() == 6, "module item count");
  expect(result.items[0]->kind == "AstPackageDecl", "package item");
  expect(result.items[1]->kind == "AstImportStmt", "import item");
  expect(result.items[2]->kind == "AstImportStmt", "from import item");
  expect(result.items[3]->kind == "AstExportStmt", "export item");
  expect(result.items[4]->kind == "AstMixinDef", "mixin item");
  expect(result.items[5]->kind == "AstClassDef", "class item");
  expect(list_field(*result.items[5], "body").values.size() == 4,
         "class body items");
}

void test_property_forms() {
  sputnik::parser::ParseModuleResult result = parse_module_raw(
      "prop answer: 42\n"
      "\n"
      "class User:\n"
      "  prop full_name:\n"
      "    get:\n"
      "      @first\n"
      "    set(value):\n"
      "      @first = value\n"
      "\n"
      "class Build:\n"
      "  class_prop version: \"20.3\"\n");
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 3, "property module item count");
  expect(result.items[0]->kind == "AstPropDef", "top-level prop kind");
  expect(string_field(*result.items[0], "name") == "answer",
         "top-level prop name");
  const sputnik::ast::ListField &user_body = list_field(*result.items[1], "body");
  expect(user_body.values.size() == 1 &&
             user_body.values[0]->kind == "AstPropDef",
         "class instance prop kind");
  expect(bool_field(*user_body.values[0], "grouped_descriptor"),
         "grouped property descriptor marker");
  expect(bool_field(*user_body.values[0], "has_getter"),
         "grouped property getter marker");
  expect(bool_field(*user_body.values[0], "has_setter"),
         "grouped property setter marker");
  expect(list_field(*user_body.values[0], "getter_body").values.size() == 1,
         "grouped property getter body");
  expect(list_field(*user_body.values[0], "setter_body").values.size() == 1,
         "grouped property setter body");
  expect(node_field(*user_body.values[0], "setter_signature").kind ==
             "AstSignature",
         "grouped property setter signature");
  const sputnik::ast::ListField &build_body = list_field(*result.items[2], "body");
  expect(build_body.values.size() == 1 &&
             build_body.values[0]->kind == "AstClassPropDef",
         "class property kind");
}

void test_attribute_forms() {
  sputnik::parser::ParseModuleResult result =
      parse_module_raw("class User:\n"
                       "  attr email\n"
                       "  attr var name from @raw_name\n"
                       "  attr set password\n");
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  const sputnik::ast::ListField &body = list_field(*result.items[0], "body");
  expect(body.values.size() == 3, "attribute class body item count");

  const Expr &email = *body.values[0];
  expect(email.kind == "AstAttrDef", "getter-only attr kind");
  expect(string_field(email, "name") == "email", "attr name");
  expect(string_field(email, "attr_mode") == "get_only",
         "getter-only attr mode");
  expect(string_field(email, "storage_field") == "email",
         "default attr storage");
  expect(bool_field(email, "has_getter") && !bool_field(email, "has_setter"),
         "getter-only attr flags");
  const Expr &email_get =
      node_field(*list_field(email, "getter_body").values[0], "expr");
  expect(email_get.kind == "AstIvar" &&
             string_field(email_get, "name") == "email",
         "getter-only attr synthetic getter body");

  const Expr &name = *body.values[1];
  expect(name.kind == "AstAttrDef", "read-write attr kind");
  expect(string_field(name, "attr_mode") == "get_set", "read-write attr mode");
  expect(string_field(name, "storage_field") == "raw_name",
         "explicit attr storage");
  expect(bool_field(name, "explicit_storage"), "explicit storage marker");
  expect(bool_field(name, "has_getter") && bool_field(name, "has_setter"),
         "read-write attr flags");
  expect(node_field(name, "setter_signature").kind == "AstSignature",
         "attr setter signature");
  expect(list_field(name, "setter_body").values.size() == 1,
         "attr setter body");

  const Expr &password = *body.values[2];
  expect(string_field(password, "attr_mode") == "set_only",
         "setter-only attr mode");
  expect(!bool_field(password, "has_getter") &&
             bool_field(password, "has_setter"),
         "setter-only attr flags");
}

void test_attribute_diagnostics() {
  sputnik::parser::ParseModuleResult missing_name =
      parse_module_raw("class User:\n"
                       "  attr from @email\n");
  expect(!missing_name.ok(), "attr missing name rejected");
  expect(!missing_name.diagnostics.empty() &&
             missing_name.diagnostics[0].code == "E_ATTR_EXPECTED_NAME",
         "attr missing name diagnostic");

  sputnik::parser::ParseModuleResult missing_storage =
      parse_module_raw("class User:\n"
                       "  attr email from\n");
  expect(!missing_storage.ok(), "attr missing storage rejected");
  expect(!missing_storage.diagnostics.empty() &&
             missing_storage.diagnostics[0].code ==
                 "E_ATTR_EXPECTED_STORAGE_FIELD",
         "attr missing storage diagnostic");

  sputnik::parser::ParseModuleResult invalid_storage =
      parse_module_raw("class User:\n"
                       "  attr email from self.email\n");
  expect(!invalid_storage.ok(), "attr invalid storage rejected");
  expect(!invalid_storage.diagnostics.empty() &&
             invalid_storage.diagnostics[0].code == "E_ATTR_INVALID_STORAGE",
         "attr invalid storage diagnostic");

  sputnik::parser::ParseModuleResult invalid_call_storage =
      parse_module_raw("class User:\n"
                       "  attr email from foo()\n");
  expect(!invalid_call_storage.ok(), "attr call storage rejected");
  expect(!invalid_call_storage.diagnostics.empty() &&
             invalid_call_storage.diagnostics[0].code ==
                 "E_ATTR_INVALID_STORAGE",
         "attr call storage diagnostic");

  sputnik::parser::ParseModuleResult invalid_class_storage =
      parse_module_raw("class User:\n"
                       "  attr email from @@shared\n");
  expect(!invalid_class_storage.ok(), "attr class storage rejected");
  expect(!invalid_class_storage.diagnostics.empty() &&
             invalid_class_storage.diagnostics[0].code ==
                 "E_ATTR_INVALID_STORAGE",
         "attr class storage diagnostic");

  sputnik::parser::ParseModuleResult invalid_context =
      parse_module_raw("attr email\n");
  expect(!invalid_context.ok(), "top-level attr rejected");
  expect(!invalid_context.diagnostics.empty() &&
             invalid_context.diagnostics[0].code == "E_ATTR_INVALID_CONTEXT",
         "attr invalid context diagnostic");
}

void test_property_parameter_diagnostic() {
  sputnik::parser::ParseModuleResult result = parse_module_raw("prop f(x): x\n");
  expect(!result.ok(), "property parameter list rejected");
  expect(!result.diagnostics.empty() &&
             result.diagnostics[0].code == "AMB_PROP_PARAM_LIST_FORBIDDEN",
         "property parameter diagnostic code");
}

void test_property_grouped_diagnostics_and_context() {
  sputnik::parser::ParseModuleResult local_result =
      parse_module_raw("def f():\n"
                       "  prop local: 1\n");
  expect(!local_result.ok(), "local property rejected by parser");
  expect(!local_result.diagnostics.empty() &&
             local_result.diagnostics[0].code == "AMB_PROP_INVALID_CONTEXT",
         "local property diagnostic code");

  sputnik::parser::ParseModuleResult setter_result =
      parse_module_raw("class Box:\n"
                       "  prop value:\n"
                       "    set(a, b):\n"
                       "      null\n");
  expect(!setter_result.ok(), "bad setter arity rejected");
  expect(!setter_result.diagnostics.empty() &&
             setter_result.diagnostics[0].code == "AMB_PROP_SETTER_ARITY",
         "bad setter arity diagnostic code");
}

void test_property_keywords_are_contextual_names() {
  sputnik::parser::ParseModuleResult result =
      parse_module_raw("prop = 1\n"
                       "class_prop = prop\n"
                       "attr = class_prop\n"
                       "box.prop\n"
                       "box.attr\n");
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 5, "contextual property keyword item count");
  const Expr &first_assign = node_field(*result.items[0], "expr");
  expect(first_assign.kind == "AstAssign", "prop assignment parses");
  expect(string_field(node_field(first_assign, "left"), "name") == "prop",
         "prop keyword remains name outside declaration form");

  const Expr &second_assign = node_field(*result.items[1], "expr");
  expect(second_assign.kind == "AstAssign", "class_prop assignment parses");
  expect(string_field(node_field(second_assign, "left"), "name") ==
             "class_prop",
         "class_prop keyword remains name outside declaration form");
  const Expr &third_assign = node_field(*result.items[2], "expr");
  expect(third_assign.kind == "AstAssign", "attr assignment parses");
  expect(string_field(node_field(third_assign, "left"), "name") == "attr",
         "attr keyword remains name outside declaration form");
  expect(result.items[3]->kind == "AstExprStmt",
         "member named prop parses as expression statement");
  expect(result.items[4]->kind == "AstExprStmt",
         "member named attr parses as expression statement");
}

void test_break_symbol_value() {
  auto expr = parse_ok("break :done\n");
  expect(expr->kind == "AstBreak", "symbol-valued break");
  const Expr &value = node_field(*expr, "value");
  expect(value.kind == "AstLiteral" && string_field(value, "token") == "SYMBOL" &&
             string_field(value, "value") == "done",
         "break retains its symbol value");
  expect(parse_module_raw("items.each |x|:\n"
                          "  break :done if x == 2\n").ok(),
         "symbol-valued break accepts a postfix condition");
}

void test_control_flow_forms() {
  const std::string source = "def choose(x):\n"
                             "  if x > 10:\n"
                             "    break x\n"
                             "  elif x == 10:\n"
                             "    x\n"
                             "  else:\n"
                             "    unless x:\n"
                             "      0\n"
                             "  case! x:\n"
                             "    when 0:\n"
                             "      1\n"
                             "    when n if n > 0:\n"
                             "      n\n"
                             "    else:\n"
                             "      -1\n"
                             "  while x < 3:\n"
                             "    x = x + 1\n"
                             "  until done?:\n"
                             "    tick()\n"
                             "  loop:\n"
                             "    break x\n"
                             "  do:\n"
                             "    x = x + 1\n"
                             "  while x < 5\n";

  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }
  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseModuleResult result = parser.parse_module_unit();
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 1, "control module item count");
  const Expr &def = *result.items[0];
  expect(def.kind == "AstDefStmt", "control def");
  const sputnik::ast::ListField &body = list_field(def, "body");
  expect(body.values.size() == 6, "control body item count");
  expect(node_field(*body.values[0], "expr").kind == "AstIf", "if stmt");
  expect(node_field(*body.values[1], "expr").kind == "AstCase", "case stmt");
  expect(node_field(*body.values[2], "expr").kind == "AstWhile", "while stmt");
  expect(node_field(*body.values[3], "expr").kind == "AstUntil", "until stmt");
  expect(node_field(*body.values[4], "expr").kind == "AstLoop", "loop stmt");
  expect(node_field(*body.values[5], "expr").kind == "AstDoWhile",
         "do while stmt");
}

void test_control_header_call_colon_boundary() {
  sputnik::parser::ParseModuleResult result = parse_module_raw(
      "if uuid.contains?(\"-\"):\n"
      "  1\n"
      "if uuid.length() == 36 and uuid.contains?(\"-\"):\n"
      "  2\n"
      "if sample >= 100 and sample <= 999:\n"
      "  3\n");
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 3, "control header regression item count");
  const Expr &contains_if = node_field(*result.items[0], "expr");
  expect(contains_if.kind == "AstIf", "contains? header parses as if");
  expect(node_field(contains_if, "cond").kind == "AstPostfixChain",
         "contains? condition remains postfix call");

  const Expr &and_if = node_field(*result.items[1], "expr");
  const Expr &and_cond = node_field(and_if, "cond");
  expect(and_cond.kind == "AstBinary", "call and condition parses");
  expect(string_field(and_cond, "op") == "and", "call and condition op");
  expect(node_field(and_cond, "right").kind == "AstPostfixChain",
         "and rhs remains postfix call");

  const Expr &range_if = node_field(*result.items[2], "expr");
  const Expr &range_cond = node_field(range_if, "cond");
  expect(range_cond.kind == "AstBinary", "comparison and condition parses");
  expect(string_field(range_cond, "op") == "and", "comparison and op");
  expect(node_field(range_cond, "left").kind == "AstBinary",
         "comparison and lhs remains comparison");
  expect(node_field(range_cond, "right").kind == "AstBinary",
         "comparison and rhs remains comparison");
}

void test_one_line_control_tails_after_newline() {
  std::unique_ptr<Expr> split_if = parse_ok(
      "if true: 1\n"
      "else: 42\n");
  expect(split_if->kind == "AstIf", "split one-line if parses");
  expect(list_field(*split_if, "then_body").values.size() == 1,
         "split one-line if then body");
  expect(list_field(*split_if, "else_body").values.size() == 1,
         "split one-line if else body");

  std::unique_ptr<Expr> split_elif = parse_ok(
      "if false: 1\n"
      "elif true: 2\n"
      "else: 3\n");
  expect(split_elif->kind == "AstIf", "split one-line elif parses");
  const sputnik::ast::ListField &outer_else =
      list_field(*split_elif, "else_body");
  expect(outer_else.values.size() == 1 && outer_else.values[0]->kind == "AstIf",
         "split one-line elif nests as else-if");
  expect(list_field(*outer_else.values[0], "else_body").values.size() == 1,
         "split one-line elif else body");

  std::unique_ptr<Expr> split_unless = parse_ok(
      "unless false: 7\n"
      "else: 8\n");
  expect(split_unless->kind == "AstUnless", "split one-line unless parses");
  expect(list_field(*split_unless, "else_body").values.size() == 1,
         "split one-line unless else body");
}

void test_try_rescue_ensure_forms() {
  std::unique_ptr<Expr> expr =
      parse_ok("try:\n"
               "  1\n"
               "rescue TypeError, ArgumentError |e|:\n"
               "  2\n"
               "ensure:\n"
               "  3\n");
  expect(expr->kind == "AstTry", "try expression parses");
  expect(list_field(*expr, "body").values.size() == 1, "try body item count");
  const sputnik::ast::ListField &rescues = list_field(*expr, "rescues");
  expect(rescues.values.size() == 1, "try rescue count");
  const Expr &rescue = *rescues.values[0];
  expect(string_field(rescue, "binding") == "e", "rescue binding parses");
  expect(list_field(rescue, "matchers").values.size() == 2,
         "comma-separated rescue matchers parse");
  expect(bool_field(*expr, "has_ensure"), "try ensure flag parses");
  expect(list_field(*expr, "ensure_body").values.size() == 1,
         "ensure body parses");

  sputnik::parser::ParseModuleResult function_handlers = parse_module_raw(
      "def load():\n"
      "  1\n"
      "rescue |e|:\n"
      "  e\n"
      "ensure:\n"
      "  2\n");
  expect(function_handlers.ok(), "function-level rescue/ensure parses");
  const Expr &def = *function_handlers.items[0];
  expect(def.kind == "AstDefStmt", "handler suffix def parses");
  expect(list_field(def, "rescues").values.size() == 1,
         "def rescue suffix parses");
  expect(bool_field(def, "has_ensure"), "def ensure suffix parses");

  sputnik::parser::ParseModuleResult rescue_after_ensure = parse_module_raw(
      "try:\n"
      "  1\n"
      "ensure:\n"
      "  2\n"
      "rescue:\n"
      "  3\n");
  expect(has_diagnostic(rescue_after_ensure, "E_RESCUE_AFTER_ENSURE"),
         "rescue after ensure is diagnosed");

  sputnik::parser::ParseModuleResult pipe_union = parse_module_raw(
      "try:\n"
      "  1\n"
      "rescue TypeError | ArgumentError |e|:\n"
      "  2\n");
  expect(has_diagnostic(pipe_union, "E_RESCUE_PIPE_UNION_FORBIDDEN"),
         "pipe-union rescue matcher spelling is diagnosed");
}

void test_throw_catch_forms() {
  std::unique_ptr<Expr> thrown = parse_ok("throw :enough, 42\n");
  expect(thrown->kind == "AstThrow", "throw expression parses");
  expect(node_field(*thrown, "tag").kind == "AstLiteral",
         "throw tag parses as literal");
  expect(string_field(node_field(*thrown, "tag"), "token") == "SYMBOL",
         "throw symbol tag token");
  expect(string_field(node_field(*thrown, "tag"), "value") == "enough",
         "throw symbol tag value");
  expect(node_field(*thrown, "value").kind == "AstLiteral",
         "throw payload parses");

  std::unique_ptr<Expr> paren_catch =
      parse_ok("catch(:enough):\n"
               "  1\n");
  expect(paren_catch->kind == "AstCatch", "paren catch expression parses");
  expect(string_field(node_field(*paren_catch, "tag"), "value") == "enough",
         "paren catch tag parses");
  expect(list_field(*paren_catch, "body").values.size() == 1,
         "paren catch body parses");

  std::unique_ptr<Expr> bare_catch =
      parse_ok("catch :enough:\n"
               "  1\n");
  expect(bare_catch->kind == "AstCatch", "bare catch expression parses");
  expect(string_field(node_field(*bare_catch, "tag"), "value") == "enough",
         "bare catch tag parses");
  expect(list_field(*bare_catch, "body").values.size() == 1,
         "bare catch body parses");
}

void test_typed_signature_surface() {
  const std::string source =
      "def load(path as Str?, headers as Map[Str, Str]:) -> Result[Str, Err]:\n"
      "  path\n";

  sputnik::lexer::Lexer lexer(source, "<test>");
  sputnik::lexer::LexResult lex_result = lexer.lex();
  if (!lex_result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(lex_result.diagnostics);
    std::exit(1);
  }
  sputnik::parser::Parser parser(lex_result.tokens);
  sputnik::parser::ParseModuleResult result = parser.parse_module_unit();
  if (!result.ok()) {
    std::cerr << sputnik::lexer::diagnostics_to_json(result.diagnostics);
    std::exit(1);
  }

  expect(result.items.size() == 1, "typed signature module item count");
  const Expr &def = *result.items[0];
  const Expr &signature = node_field(def, "signature");
  expect(string_field(signature, "return_type_expr") == "Result[Str, Err]",
         "return TypeTerm preserved");
  const sputnik::ast::ListField &params = list_field(signature, "params");
  expect(params.values.size() == 2, "typed param count");
  expect(string_field(*params.values[0], "type_expr") == "Str?",
         "optional param TypeTerm preserved");
  expect(string_field(*params.values[1], "type_expr") == "Map[Str, Str]",
         "generic keyword param TypeTerm preserved");
}

bool has_bool_field(const Expr &expr, const std::string &name) {
  for (const sputnik::ast::BoolField &field : expr.bool_fields) {
    if (field.name == name) {
      return true;
    }
  }
  return false;
}

void test_native_packages() {
  {
    auto module = parse_module_raw(
        "native def wait(timeout as Int) -> Int from \"unit.wait\" blocking\n"
        "native def fallback(value) from \"unit.fallback\" blocking: value\n"
        "native class Pool from \"unit.Pool\" borrowed:\n"
        "  def acquire(timeout as Int) from \"unit.acquire\" blocking\n"
        "blocking = 1\n"
        "def blocking(): 2\n");
    expect(module.ok(), "blocking modifier parses on free and handle bindings");
    expect(bool_field(*module.items[0], "native_blocking") &&
               bool_field(*module.items[1], "native_blocking") &&
               bool_field(*list_field(*module.items[2], "body").values[0], "native_blocking"),
           "blocking modifier is carried only by native definitions");
    expect(string_field(*module.items[4], "name") == "blocking" &&
               !has_bool_field(*module.items[4], "native_blocking"),
           "blocking remains an ordinary identifier");
    expect(has_diagnostic(parse_module_raw("def wait() blocking: 1\n"),
                          "E_NATIVE_BLOCKING_CONTEXT"),
           "blocking modifier requires a native binding");
    expect(!parse_module_raw("native def wait() from \"unit.wait\" blocking blocking\n").ok(),
           "duplicate blocking modifier is rejected");
  }
  // Accelerated free function: `native def ... from "..."` with a fallback body.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "native def hash(data: Bytes) -> Bytes from \"blake3.hash\":\n"
        "  data\n");
    expect(module.ok(), "native def parses");
    expect(module.items.size() == 1, "native def yields one item");
    const Expr &def = *module.items[0];
    expect(def.kind == "AstDefStmt", "native def is AstDefStmt");
    expect(string_field(def, "name") == "hash", "native def name");
    expect(bool_field(def, "is_native"), "native def is_native");
    expect(!bool_field(def, "native_only"), "accelerated def is not leaf");
    expect(string_field(def, "native_binding") == "blake3.hash",
           "native def binding text");
    expect(!list_field(def, "body").values.empty(), "native def keeps body");
  }

  // Native class with required ownership marker + bodiless native-only methods.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "native class Hasher from \"blake3.Hasher\" owned:\n"
        "  def init() from \"blake3.hasher_new\"\n"
        "  def update!(data: Bytes) -> self from \"blake3.hasher_update\"\n"
        "  def destroy!() from \"blake3.hasher_free\"\n");
    expect(module.ok(), "native class parses");
    const Expr &cls = *module.items[0];
    expect(cls.kind == "AstClassDef", "native class is AstClassDef");
    expect(bool_field(cls, "is_native"), "native class is_native");
    expect(string_field(cls, "ownership") == "owned", "ownership marker owned");
    expect(string_field(cls, "native_binding") == "blake3.Hasher",
           "native class binding");
    const sputnik::ast::ListField &body = list_field(cls, "body");
    expect(body.values.size() == 3, "native class has three methods");
    const Expr &init = *body.values[0];
    expect(init.kind == "AstDefStmt", "method is AstDefStmt");
    expect(string_field(init, "name") == "init", "first method name");
    expect(bool_field(init, "native_only"), "bodiless method is native-only");
    expect(string_field(init, "native_binding") == "blake3.hasher_new",
           "method binding text");
    expect(!list_field(init, "body").values.empty(),
           "leaf method gets a synthesized NativeRequiredError fallback body");
    const Expr &update = *body.values[1];
    expect(string_field(update, "native_binding") == "blake3.hasher_update",
           "-> self return type does not swallow the from clause");
  }

  // borrowed / collected markers parse.
  {
    sputnik::parser::ParseModuleResult borrowed = parse_module_raw(
        "native class B from \"z.B\" borrowed\n");
    expect(borrowed.ok() &&
               string_field(*borrowed.items[0], "ownership") == "borrowed",
           "borrowed marker");
    sputnik::parser::ParseModuleResult collected = parse_module_raw(
        "native class C from \"z.C\" collected:\n"
        "  def destroy!() from \"z.free\"\n");
    expect(collected.ok() &&
               string_field(*collected.items[0], "ownership") == "collected",
           "collected marker");
  }

  // Missing ownership marker is rejected.
  {
    sputnik::parser::ParseModuleResult module =
        parse_module_raw("native class C from \"z.C\"\n");
    expect(has_diagnostic(module, "E_NATIVE_CLASS_OWNERSHIP_REQUIRED"),
           "native class without ownership marker is rejected");
  }

  // A `from` binding outside `native def` / a native class is rejected.
  {
    sputnik::parser::ParseModuleResult module =
        parse_module_raw("def f() from \"x.y\"\n");
    expect(has_diagnostic(module, "E_NATIVE_BINDING_CONTEXT"),
           "plain def with a from-binding outside a native class is rejected");
  }

  // `owned` without a destroy! reclaim is rejected.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "native class C from \"z.C\" owned:\n  def init() from \"z.new\"\n");
    expect(has_diagnostic(module, "E_NATIVE_OWNED_REQUIRES_DESTRUCTOR"),
           "owned native class without destroy! is rejected");
  }

  // `borrowed` with a destroy! reclaim is rejected.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "native class B from \"z.B\" borrowed:\n"
        "  def destroy!() from \"z.free\"\n");
    expect(has_diagnostic(module, "E_NATIVE_BORROWED_FORBIDS_DESTRUCTOR"),
           "borrowed native class with destroy! is rejected");
  }

  // `native`, `owned`, `collected` remain ordinary identifiers off the slot.
  {
    sputnik::parser::ParseModuleResult assign = parse_module_raw("native = 3\n");
    expect(assign.ok() && assign.items[0]->kind != "AstDefStmt",
           "native is an ordinary identifier when assigned");
    sputnik::parser::ParseModuleResult owned_assign =
        parse_module_raw("owned = 1\n");
    expect(owned_assign.ok(), "owned is an ordinary identifier");
    sputnik::parser::ParseModuleResult def_named_native =
        parse_module_raw("def native():\n  1\n");
    expect(def_named_native.ok(), "def named native parses");
    const Expr &def = *def_named_native.items[0];
    expect(def.kind == "AstDefStmt" && string_field(def, "name") == "native",
           "def native() is a plain def named native");
    expect(!has_bool_field(def, "is_native"),
           "a plain def carries no is_native marker");
  }

  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "class Error < NativeError\n"
        "class StepError < Error\n");
    expect(module.ok(), "bodyless error classes parse");
    expect(module.items.size() == 2, "bodyless classes yield items");
    expect(module.items[0]->kind == "AstClassDef", "error class uses class AST");
    expect(string_field(*module.items[0], "name") == "Error",
           "bodyless class name");
    expect(string_field(*module.items[0], "superclass") == "NativeError",
           "native error ancestry is explicit");
    expect(string_field(*module.items[1], "superclass") == "Error",
           "error ancestry is inherited");
    expect(list_field(*module.items[0], "body").values.empty(),
           "bodyless class has an empty body");

    sputnik::parser::ParseModuleResult error_assign =
        parse_module_raw("error = 1\n");
    expect(error_assign.ok(), "error is an ordinary identifier");

    sputnik::parser::ParseModuleResult old_error =
        parse_module_raw("error Sqlite3.Error < NativeError\n");
    expect(old_error.items.empty() || old_error.items[0]->kind != "AstClassDef",
           "legacy error spelling is not a declaration alias");
  }
}

void test_macro_def_surface() {
  // `macro def` (M0): the compile-time authoring form. Mirrors the `native`
  // contextual modifier and tags the def node with is_macro.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "macro def assert(check):\n"
        "  check\n");
    expect(module.ok(), "macro def parses");
    expect(module.items.size() == 1, "macro def yields one item");
    const Expr &def = *module.items[0];
    expect(def.kind == "AstDefStmt", "macro def is AstDefStmt");
    expect(string_field(def, "name") == "assert", "macro def name");
    expect(bool_field(def, "is_macro"), "macro def is_macro");
    expect(!list_field(def, "body").values.empty(), "macro def keeps body");
  }

  // A macro with a parameter list still routes through the standard signature
  // path (so the node is uniformly tagged), not the clause/many-def path.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "macro def swap(a, b):\n"
        "  a\n");
    expect(module.ok(), "macro def with params parses");
    const Expr &def = *module.items[0];
    expect(def.kind == "AstDefStmt", "macro def with params is AstDefStmt");
    expect(bool_field(def, "is_macro"), "macro def with params is_macro");
  }

  // `macro` stays an ordinary identifier everywhere except immediately before
  // `def` — no new hard keyword is introduced.
  {
    sputnik::parser::ParseModuleResult assign = parse_module_raw("macro = 1\n");
    expect(assign.ok(), "macro is an ordinary identifier in assignment");
    sputnik::parser::ParseModuleResult def_named_macro =
        parse_module_raw("def macro():\n  1\n");
    expect(def_named_macro.ok(), "def named macro parses");
    const Expr &def = *def_named_macro.items[0];
    expect(def.kind == "AstDefStmt" && string_field(def, "name") == "macro",
           "def macro() is a plain def named macro");
    expect(!has_bool_field(def, "is_macro"),
           "a plain def carries no is_macro marker");
  }
}

void test_string_tag_surface() {
  // `string_tag macro def` (§8.5): the declared-surface modifier for tag
  // macros. The def is tagged both is_macro and is_string_tag.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "string_tag macro def sql(t as Ast.StringTemplate):\n"
        "  return t\n");
    expect(module.ok(), "string_tag macro def parses");
    expect(module.items.size() == 1, "string_tag macro def yields one item");
    const Expr &def = *module.items[0];
    expect(def.kind == "AstDefStmt", "string_tag macro def is AstDefStmt");
    expect(string_field(def, "name") == "sql", "string_tag macro def name");
    expect(bool_field(def, "is_macro"), "string_tag macro def is_macro");
    expect(bool_field(def, "is_string_tag"),
           "string_tag macro def is_string_tag");
  }

  // `string_tag` stays an ordinary identifier everywhere except immediately
  // before `macro def`.
  {
    sputnik::parser::ParseModuleResult assign =
        parse_module_raw("string_tag = 1\n");
    expect(assign.ok(), "string_tag is an ordinary identifier in assignment");
    sputnik::parser::ParseModuleResult plain =
        parse_module_raw("macro def sql(t):\n  return t\n");
    expect(plain.ok(), "plain macro def named sql parses");
    expect(!has_bool_field(*plain.items[0], "is_string_tag"),
           "a plain macro def carries no is_string_tag marker");
  }
}

void test_percent_control_lines() {
  // §6 `%`-control lines: inside a macro body a line-leading `%` marks a
  // compile-time statement (macro_control); mid-expression `%` stays modulo.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "macro def m(x):\n"
        "  %n = 7 % 4\n"
        "  #{x} + 1\n");
    expect(module.ok(), "%-control line parses inside a macro body");
    const Expr &def = *module.items[0];
    const auto &body = list_field(def, "body").values;
    expect(body.size() == 2, "macro body keeps both lines");
    expect(bool_field(*body[0], "macro_control"),
           "%-line statement carries macro_control");
    expect(!has_bool_field(*body[1], "macro_control"),
           "template line carries no macro_control marker");
  }

  // Outside a macro body a line-leading `%` keeps its pre-existing meaning
  // (it is not a statement form; the pattern-assignment path rejects it at
  // pattern compile, not here).
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "def f():\n"
        "  y = 7 % 4\n"
        "  y\n");
    expect(module.ok(), "modulo in ordinary code is untouched");
  }
}

void test_quote_surface() {
  // `quote:` (block form) yields an AstQuote whose body is unevaluated AST.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "q = quote:\n"
        "  x + 1\n");
    expect(module.ok(), "quote block parses");
    const Expr &assign = node_field(*module.items[0], "expr");
    expect(assign.kind == "AstAssign", "quote is assignment RHS");
    const Expr &quote = node_field(assign, "right");
    expect(quote.kind == "AstQuote", "quote node kind");
    const sputnik::ast::ListField &body = list_field(quote, "body");
    expect(body.values.size() == 1, "quote body has one statement");
    expect(node_field(*body.values[0], "expr").kind == "AstBinary",
           "quoted body preserves ordinary AST");
  }

  // Quoted syntax is validated where it is spliced, not where the quote is
  // written. Class-injection macros can therefore quote class-only members.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "quote:\n"
        "  include Shared\n");
    expect(module.ok(), "quote can represent a class-only include member");
    const Expr &quote = node_field(*module.items[0], "expr");
    const sputnik::ast::ListField &body = list_field(quote, "body");
    expect(body.values.size() == 1 &&
               body.values[0]->kind == "AstIncludeStmt",
           "quoted include preserves its member AST");

    sputnik::parser::ParseModuleResult ordinary =
        parse_module_raw("include Shared\n");
    expect(!ordinary.ok(), "ordinary module-level include remains invalid");
  }

  // Inside a quote, unquote / unquote_splice are splice holes.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "quote:\n"
        "  unquote(a)\n"
        "  unquote_splice(b)\n");
    expect(module.ok(), "quote with splices parses");
    const Expr &quote = node_field(*module.items[0], "expr");
    expect(quote.kind == "AstQuote", "bare quote statement");
    const sputnik::ast::ListField &body = list_field(quote, "body");
    expect(body.values.size() == 2, "two splice statements");
    const Expr &u = node_field(*body.values[0], "expr");
    expect(u.kind == "AstUnquote", "unquote hole");
    expect(node_field(u, "expr").kind == "AstName", "unquote wraps its expr");
    const Expr &us = node_field(*body.values[1], "expr");
    expect(us.kind == "AstUnquoteSplice", "unquote_splice hole");
  }

  // `unhygienic(name)` inside a quote is the hygiene escape hatch (§9); it parses
  // to an AstUnhygienic node (consumed by quote lowering into an unmarked name).
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "quote:\n"
        "  f(unhygienic(x))\n");
    expect(module.ok(), "unhygienic in a quote parses");
    const Expr &quote = node_field(*module.items[0], "expr");
    const sputnik::ast::ListField &body = list_field(quote, "body");
    const Expr &chain = node_field(*body.values[0], "expr");
    const sputnik::ast::ListField &tails = list_field(chain, "tails");
    const sputnik::ast::ListField &args = list_field(*tails.values[0], "args");
    expect(args.values[0]->kind == "AstUnhygienic",
           "unhygienic parses to AstUnhygienic in argument position");
    // Outside a quote, `unhygienic` stays an ordinary identifier/call.
    sputnik::parser::ParseModuleResult call =
        parse_module_raw("y = unhygienic(z)\n");
    expect(call.ok(), "unhygienic outside a quote is an ordinary call");
    const Expr &rhs = node_field(node_field(*call.items[0], "expr"), "right");
    expect(rhs.kind == "AstPostfixChain",
           "unhygienic outside a quote is not special");
  }

  // Contextual, not a keyword: `unquote(...)` outside a quote is an ordinary
  // call, `quote`/`unquote` remain usable identifiers, and inline `quote:` in a
  // map literal is a plain key (block form needs a trailing newline).
  {
    sputnik::parser::ParseModuleResult call = parse_module_raw("y = unquote(z)\n");
    expect(call.ok(), "unquote outside quote parses");
    const Expr &rhs = node_field(node_field(*call.items[0], "expr"), "right");
    expect(rhs.kind == "AstPostfixChain",
           "unquote outside a quote stays an ordinary call");
    sputnik::parser::ParseModuleResult ident =
        parse_module_raw("quote = 1\nunquote = 2\n");
    expect(ident.ok(), "quote/unquote are ordinary identifiers");
    sputnik::parser::ParseModuleResult map = parse_module_raw("m = {quote: 1}\n");
    expect(map.ok(), "inline quote: is a plain map key");
    const Expr &lit = node_field(node_field(*map.items[0], "expr"), "right");
    expect(lit.kind == "AstMapLiteral", "map literal with quote key parses");
  }
}

void test_template_splice_surface() {
  // M4 template surface: inside a `macro def` body, `#{expr}` is a splice
  // hole (sugar for unquote), `#{*expr}` a sibling splice (unquote_splice).
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "macro def twice(x):\n"
        "  #{x} + #{x}\n");
    expect(module.ok(), "template splice parses");
    const Expr &def = *module.items[0];
    const sputnik::ast::ListField &body = list_field(def, "body");
    const Expr &sum = node_field(*body.values[0], "expr");
    expect(sum.kind == "AstBinary", "template body is ordinary AST");
    expect(node_field(sum, "left").kind == "AstUnquote",
           "#{x} parses to AstUnquote");
    expect(node_field(node_field(sum, "left"), "expr").kind == "AstName",
           "splice hole wraps its expression");
  }

  // `#{*list}` in argument position parses to AstUnquoteSplice; a line
  // starting with a splice hole is code, not a comment.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "macro def call_all(*xs):\n"
        "  f(1, #{*xs})\n"
        "  #{xs}\n");
    expect(module.ok(), "sibling splice parses");
    const Expr &def = *module.items[0];
    const sputnik::ast::ListField &body = list_field(def, "body");
    const Expr &chain = node_field(*body.values[0], "expr");
    const sputnik::ast::ListField &tails = list_field(chain, "tails");
    const sputnik::ast::ListField &args = list_field(*tails.values[0], "args");
    expect(args.values.size() == 2 &&
               args.values[1]->kind == "AstUnquoteSplice",
           "#{*xs} parses to AstUnquoteSplice");
    expect(node_field(*body.values[1], "expr").kind == "AstUnquote",
           "a line-leading #{ opens a splice hole inside a macro body");
  }

  // One-line macro bodies carry the template surface too.
  {
    sputnik::parser::ParseModuleResult module =
        parse_module_raw("macro def inc(x): #{x} + 1\n");
    expect(module.ok(), "one-line template body parses");
    const Expr &def = *module.items[0];
    const sputnik::ast::ListField &body = list_field(def, "body");
    const Expr &sum = node_field(*body.values[0], "expr");
    expect(sum.kind == "AstBinary" &&
               node_field(sum, "left").kind == "AstUnquote",
           "one-line body splice hole parses");
  }

  // The macro body parses at quote depth, so the kernel splice vocabulary
  // (`unquote` / `unhygienic`) is live in templates without an explicit quote.
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "macro def m(x):\n"
        "  unquote(x) + unhygienic(y)\n");
    expect(module.ok(), "kernel splices parse in template body");
    const Expr &def = *module.items[0];
    const sputnik::ast::ListField &body = list_field(def, "body");
    const Expr &sum = node_field(*body.values[0], "expr");
    expect(node_field(sum, "left").kind == "AstUnquote",
           "unquote is live in a macro body");
    expect(node_field(sum, "right").kind == "AstUnhygienic",
           "unhygienic is live in a macro body");
  }

  // Outside a macro-def body `#{` keeps its comment reading: an inline `#{`
  // comments out the rest of the line, and bare `#` comments inside macro
  // bodies stay comments.
  {
    sputnik::parser::ParseModuleResult outside =
        parse_module_raw("y = 1 #{not_a_splice}\n");
    expect(outside.ok(), "#{ outside a macro body stays a comment");
    const Expr &rhs =
        node_field(node_field(*outside.items[0], "expr"), "right");
    expect(rhs.kind == "AstLiteral", "the commented tail is dropped");
    sputnik::parser::ParseModuleResult inside = parse_module_raw(
        "macro def m(x):\n"
        "  # plain comment\n"
        "  #{x} + 1\n");
    expect(inside.ok(), "bare # in a macro body is still a comment");
    const Expr &def = *inside.items[0];
    expect(list_field(def, "body").values.size() == 1,
           "comment line contributes no body statement");
  }
}

void test_export_macro_marker() {
  // `export macro name [as public]` marks a compile-time macro export (§11);
  // unmarked items and `macro` as an exported identifier are unaffected.
  {
    sputnik::parser::ParseModuleResult module =
        parse_module_raw("export macro sql as psql, helper\n");
    expect(module.ok(), "export macro parses");
    const sputnik::ast::ListField &items = list_field(*module.items[0], "items");
    expect(items.values.size() == 2, "two export items");
    expect(bool_field(*items.values[0], "is_macro"),
           "macro-marked item carries is_macro");
    expect(string_field(*items.values[0], "local_name") == "sql" &&
               string_field(*items.values[0], "public_name") == "psql",
           "macro export keeps local/public names");
    expect(!has_bool_field(*items.values[1], "is_macro"),
           "unmarked export item has no is_macro field");
  }
  {
    sputnik::parser::ParseModuleResult module =
        parse_module_raw("export macro as m\n");
    expect(module.ok(), "exporting an identifier named macro parses");
    const sputnik::ast::ListField &items = list_field(*module.items[0], "items");
    expect(items.values.size() == 1 &&
               string_field(*items.values[0], "local_name") == "macro" &&
               string_field(*items.values[0], "public_name") == "m" &&
               !has_bool_field(*items.values[0], "is_macro"),
           "`export macro as m` exports the identifier `macro`");
  }
}

void test_bare_block_suffix_statement() {
  {
    auto module = parse_module_raw("respond:\n  json: {ok: true}\n  text: value\n");
    expect(module.ok(), "adjacent bare inline blocks accept maps and names");
    const auto &respond = node_field(*module.items[0], "expr");
    const auto &block = node_field(*list_field(respond, "tails").values[0], "block");
    expect(list_field(block, "body").values.size() == 2, "inline branches remain separate");
    for (const auto &item : list_field(block, "body").values)
      expect(list_field(node_field(*item, "expr"), "tails").values[0]->kind == "AstTailBlockSuffix", "inline branch is a block suffix");
    auto symbol = parse_module_raw("method :symbol\n");
    expect(symbol.ok(), "spaced symbol arguments remain valid");
    auto expression = parse_module_raw("result = respond:\n  json: {ok: true}\n");
    expect(expression.ok(), "bare block suffix is also an expression");
  }
  // M5 trigger surface: `name:` + INDENT at statement position parses to a
  // postfix chain whose only tail is a block suffix (the macro DSL entry).
  {
    sputnik::parser::ParseModuleResult module = parse_module_raw(
        "routes:\n"
        "  f(1)\n");
    expect(module.ok(), "paren-less block suffix statement parses");
    const Expr &chain = node_field(*module.items[0], "expr");
    expect(chain.kind == "AstPostfixChain", "bare block suffix is a chain");
    expect(node_field(chain, "base").kind == "AstName" &&
               string_field(node_field(chain, "base"), "name") == "routes",
           "chain base is the macro name");
    const sputnik::ast::ListField &tails = list_field(chain, "tails");
    expect(tails.values.size() == 1 &&
               tails.values[0]->kind == "AstTailBlockSuffix",
           "single block-suffix tail");
    const Expr &block = node_field(*tails.values[0], "block");
    expect(block.kind == "AstBlock" &&
               list_field(block, "body").values.size() == 1,
           "block carries the indented body");
  }

  // Control headers, map keys and quote keep their existing readings.
  {
    sputnik::parser::ParseModuleResult control = parse_module_raw(
        "if ready:\n"
        "  1\n");
    expect(control.ok(), "if-header colon is not a block suffix");
    expect(node_field(*control.items[0], "expr").kind == "AstIf",
           "if statement still parses");
    sputnik::parser::ParseModuleResult map = parse_module_raw("m = {routes: 1}\n");
    expect(map.ok(), "map key colon is not a block suffix");
    sputnik::parser::ParseModuleResult quoted = parse_module_raw(
        "quote:\n"
        "  1\n");
    expect(quoted.ok(), "quote block still parses");
    expect(node_field(*quoted.items[0], "expr").kind == "AstQuote",
           "quote keeps its quasiquote node");
  }
}

void test_v20_9_named_multiblock_surface() {
  sputnik::parser::ParseModuleResult signature = parse_module_raw(
      "def request(url, &success as Handler:, &error: null, &body):\n"
      "  null\n");
  expect(signature.ok(), "named callable signature parses");
  const Expr &def = *signature.items[0];
  const sputnik::ast::ListField &params =
      list_field(node_field(def, "signature"), "params");
  expect(params.values.size() == 4, "named callable signature arity");
  expect(params.values[1]->kind == "AstNamedCallableParameter",
         "required named callable preserves surface AST");
  expect(string_field(*params.values[1], "param_kind") == "keyword" &&
             string_field(*params.values[1], "type_expr") == "Handler" &&
             bool_field(*params.values[1], "source_named_callable"),
         "required named callable metadata");
  expect(params.values[2]->kind == "AstNamedCallableParameter" &&
             bool_field(*params.values[2], "nullable_by_null_default") &&
             bool_field(*params.values[2], "nullable_named_callable"),
         "null default marks optional nullable callable");
  expect(params.values[3]->kind == "AstParam" &&
             string_field(*params.values[3], "param_kind") == "block",
         "final anonymous block parameter remains independent");

  sputnik::parser::ParseModuleResult call = parse_module_raw(
      "request(url, success: &handler) with:\n"
      "  result |value|:\n"
      "    value\n"
      "  failed:\n"
      "    _1\n");
  expect(call.ok(), "named multiblock call parses");
  const Expr &chain = node_field(*call.items[0], "expr");
  const sputnik::ast::ListField &tails = list_field(chain, "tails");
  expect(tails.values.size() == 2 &&
             tails.values[1]->kind == "AstTailMultiblockSuffix",
         "multiblock is a distinct postfix tail");
  const Expr &suffix = node_field(*tails.values[1], "suffix");
  expect(suffix.kind == "AstMultiblockSuffix",
         "multiblock suffix preserves surface AST");
  const sputnik::ast::ListField &entries = list_field(suffix, "entries");
  expect(entries.values.size() == 2 &&
             entries.values[0]->kind == "AstNamedBlockEntry" &&
             string_field(*entries.values[0], "name") == "result" &&
             string_field(*entries.values[1], "name") == "failed",
         "arbitrary entry names and source order are preserved");
  expect(list_field(*entries.values[0], "params").values.size() == 1 &&
             list_field(*entries.values[1], "params").values.empty(),
         "explicit and placeholder entry parameter forms stay distinct");

  const sputnik::ast::ListField &args = list_field(*tails.values[0], "args");
  expect(args.values[1]->kind == "AstKeywordArg" &&
             node_field(*args.values[1], "value").kind == "AstCallableRef",
         "callable reference keyword value is not a block-pass");

  sputnik::parser::ParseModuleResult contextual =
      parse_module_raw("with = 1\nwith\n");
  expect(contextual.ok(), "with remains a contextual identifier");
}

void test_v20_9_named_multiblock_parser_diagnostics() {
  expect(parse_module_raw("call(value, option: 1, &body)\n").ok(),
         "a trailing block pass is allowed after keyword arguments");
  expect(has_diagnostic(parse_module_raw(
                            "callback with:\n"
                            "  success:\n"
                            "    null\n"),
                        "AMB_MULTIBLOCK_TARGET"),
         "multiblock requires a completed call segment");
  expect(has_diagnostic(parse_module_raw("callback() with:\n"),
                        "AMB_MULTIBLOCK_EMPTY"),
         "empty multiblock is rejected");
  expect(has_diagnostic(parse_module_raw(
                            "callback() with:\n"
                            "  success 1\n"),
                        "AMB_MULTIBLOCK_ENTRY"),
         "malformed multiblock entry is rejected");
  expect(has_diagnostic(parse_module_raw(
                            "def bad(&@success:):\n"
                            "  null\n"),
                        "AMB_NAMED_CALLABLE_PARAM_FORM"),
         "auto-assign named callable parameter is rejected");
  expect(has_diagnostic(parse_module_raw(
                            "def bad(&(left, right):):\n"
                            "  null\n"),
                        "AMB_NAMED_CALLABLE_PARAM_FORM"),
         "pattern named callable parameter is rejected");
  expect(has_diagnostic(parse_module_raw(
                            "def bad(&success: *rest):\n"
                            "  null\n"),
                        "AMB_NAMED_CALLABLE_PARAM_FORM"),
         "rest default on a named callable parameter is rejected");
  expect(has_diagnostic(parse_module_raw(
                            "operation(&body) with:\n"
                            "  success:\n"
                            "    null\n"),
                        "AMB_MULTIBLOCK_ANON_BLOCK_CONFLICT"),
         "multiblock conflicts with trailing block-pass");
  expect(has_diagnostic(parse_module_raw(
                            "operation():\n"
                            "  null\n"
                            "with:\n"
                            "  success:\n"
                            "    null\n"),
                        "AMB_MULTIBLOCK_ANON_BLOCK_CONFLICT"),
         "multiblock conflicts with anonymous block suffix");
}

void test_external_template_annotation_surface() {
  const std::vector<sputnik::templates::SourceFormat> formats{
      {".text.sv", "views", "text"}};
  int loads = 0;
  const auto loader = [&loads](const std::string &, const std::string &) {
    ++loads;
    return sputnik::templates::SourceInput{"page.text.sv", "#{title}"};
  };
  const std::string source = "template \"./page.text.sv\"\ndef page(title)\n";
  auto parsed = parse_module_raw(source);
  expect(parsed.ok(), "sigil-less template annotation parses as an ordinary call");
  auto result = sputnik::templates::prepare(parsed.items, "views.s", source,
                                           formats, loader);
  expect(result.ok() && loads == 1 && result.sources.size() == 1,
         "sigil-less annotation loads one external body");

  for (const std::string ordinary : {
           "class View:\n  def init(@template)\n"
           "  def body(): @template(\"value\")\n",
           "def invoke(template): template(\"value\")\n",
           "def template(value): value\ntemplate(\"value\")\n",
           "template = 42\ntemplate(\"value\")\n",
           "from views import body as template\ntemplate(\"value\")\n",
           "import views as template\ntemplate(\"value\")\n"}) {
    auto scope = parse_module_raw(ordinary);
    expect(scope.ok(), "ordinary template-named binding parses");
    loads = 0;
    auto prepared = sputnik::templates::prepare(scope.items, "ordinary.s",
                                               ordinary, formats, loader);
    expect(prepared.ok() && loads == 0 && prepared.sources.empty(),
           "ivar, local call and module function are not external annotations");
  }
}

} // namespace

int main() {
  test_external_template_annotation_surface();
  test_precedence();
  test_compound_assignment();
  test_new_binary_operators();
  test_index_method_names();
  test_comparison_chains();
  test_bare_call();
  test_dot_call_segment();
  test_callable_references();
  test_safe_nav_and_index();
  test_optional_bracket_access();
  test_inline_block_chain_boundary();
  test_it_placeholder_aliases();
  test_indented_block_suffix_body();
  test_indented_postfix_continuation();
  test_call_arguments_do_not_cross_statement_lines();
  test_indented_boolean_continuation();
  test_module_stray_indent_progresses();
  test_unicode_names();
  test_range_precedence();
  test_v20_4_range_surface();
  test_collection_literals();
  test_v20_7_spread_surface();
  test_inline_conditional_expression();
  test_conditional_collection_elements();
  test_conditional_chain_segments();
  test_string_literal_surface();
  test_inline_conditional_diagnostics();
  test_clause_def_forms();
  test_effect_row_signature();
  test_pattern_assignment_and_block_param_patterns();
  test_module_forms();
  test_relative_import_forms();
  test_property_forms();
  test_attribute_forms();
  test_attribute_diagnostics();
  test_property_parameter_diagnostic();
  test_property_grouped_diagnostics_and_context();
  test_property_keywords_are_contextual_names();
  test_break_symbol_value();
  test_control_flow_forms();
  test_control_header_call_colon_boundary();
  test_one_line_control_tails_after_newline();
  test_try_rescue_ensure_forms();
  test_throw_catch_forms();
  test_typed_signature_surface();
  test_native_packages();
  test_macro_def_surface();
  test_string_tag_surface();
  test_percent_control_lines();
  test_quote_surface();
  test_template_splice_surface();
  test_export_macro_marker();
  test_bare_block_suffix_statement();
  test_v20_9_named_multiblock_surface();
  test_v20_9_named_multiblock_parser_diagnostics();
  std::cout << "parser_tests: ok\n";
  return 0;
}
