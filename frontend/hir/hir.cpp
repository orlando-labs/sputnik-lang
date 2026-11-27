#include "frontend/foreign_import.h"
#include "frontend/hir/hir.h"
#include "frontend/pattern/pattern.h"

#include <algorithm>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

namespace sputnik::hir {
namespace {

using Node = ast::Expr;

struct RefKey {
  int scope_index = -1;
  std::size_t start_offset = 0;
  std::size_t end_offset = 0;
  std::string name;
  std::string context;
  std::string ref_kind;
  std::string file;

  bool operator<(const RefKey &other) const {
    if (file != other.file) return file < other.file;
    if (scope_index != other.scope_index) {
      return scope_index < other.scope_index;
    }
    if (start_offset != other.start_offset) {
      return start_offset < other.start_offset;
    }
    if (end_offset != other.end_offset) {
      return end_offset < other.end_offset;
    }
    if (name != other.name) {
      return name < other.name;
    }
    if (context != other.context) {
      return context < other.context;
    }
    return ref_kind < other.ref_kind;
  }
};

struct CapturePlan {
  const binder::Binding *binding = nullptr;
  std::string slot;
  std::string source_kind;
  std::string source_slot;
};

struct ScopeLookupKey {
  std::string kind;
  std::string owner;
  std::string file;
  std::size_t start_offset = 0;
  std::size_t end_offset = 0;

  bool operator<(const ScopeLookupKey &other) const {
    if (kind != other.kind) {
      return kind < other.kind;
    }
    if (owner != other.owner) {
      return owner < other.owner;
    }
    if (file != other.file) {
      return file < other.file;
    }
    if (start_offset != other.start_offset) {
      return start_offset < other.start_offset;
    }
    return end_offset < other.end_offset;
  }
};

std::string json_escape(const std::string &value) {
  std::ostringstream out;
  for (unsigned char c : value) {
    switch (c) {
    case '"':
      out << "\\\"";
      break;
    case '\\':
      out << "\\\\";
      break;
    case '\b':
      out << "\\b";
      break;
    case '\f':
      out << "\\f";
      break;
    case '\n':
      out << "\\n";
      break;
    case '\r':
      out << "\\r";
      break;
    case '\t':
      out << "\\t";
      break;
    default:
      if (c < 0x20) {
        out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
            << static_cast<int>(c) << std::dec << std::setfill(' ');
      } else {
        out << static_cast<char>(c);
      }
    }
  }
  return out.str();
}

void append_position_json(std::ostringstream &out,
                          const lexer::Position &position) {
  out << "{\"line\":" << position.line << ",\"col\":" << position.col
      << ",\"offset\":" << position.offset << "}";
}

void append_span_json(std::ostringstream &out, const lexer::Span &span) {
  out << "{\"file\":\"" << json_escape(span.file) << "\",\"start\":";
  append_position_json(out, span.start);
  out << ",\"end\":";
  append_position_json(out, span.end);
  out << "}";
}

const std::string *string_field(const ast::Expr &expr,
                                const std::string &name) {
  for (const ast::StringField &field : expr.string_fields) {
    if (field.name == name) {
      return &field.value;
    }
  }
  return nullptr;
}

std::string string_value(const ast::Expr &expr, const std::string &name) {
  const std::string *value = string_field(expr, name);
  return value == nullptr ? "" : *value;
}

bool bool_value(const ast::Expr &expr, const std::string &name) {
  for (const ast::BoolField &field : expr.bool_fields) {
    if (field.name == name) {
      return field.value;
    }
  }
  return false;
}

bool contains_nonlocal_return_for_block(const ast::Expr &expr,
                                        bool root = true) {
  if (!root && expr.kind == "AstBlock" && bool_value(expr, "lambda_literal")) {
    return false;
  }
  if (!root && (expr.kind == "AstDefStmt" || expr.kind == "AstClassMethodDef" ||
                expr.kind == "AstClauseDef")) {
    return false;
  }
  if (expr.kind == "AstReturn") {
    return true;
  }
  for (const ast::NodeField &field : expr.node_fields) {
    if (field.value != nullptr &&
        contains_nonlocal_return_for_block(*field.value, false)) {
      return true;
    }
  }
  for (const ast::ListField &field : expr.list_fields) {
    for (const std::unique_ptr<ast::Expr> &value : field.values) {
      if (value != nullptr &&
          contains_nonlocal_return_for_block(*value, false)) {
        return true;
      }
    }
  }
  return false;
}

const ast::Expr *node_field(const ast::Expr &expr, const std::string &name) {
  for (const ast::NodeField &field : expr.node_fields) {
    if (field.name == name) {
      return field.value.get();
    }
  }
  return nullptr;
}

const ast::ListField *list_field(const ast::Expr &expr,
                                 const std::string &name) {
  for (const ast::ListField &field : expr.list_fields) {
    if (field.name == name) {
      return &field;
    }
  }
  return nullptr;
}

bool has_non_empty_list_field(const ast::Expr &expr, const std::string &name) {
  const ast::ListField *field = list_field(expr, name);
  return field != nullptr && !field->values.empty();
}

ast::ListField *mutable_list_field(ast::Expr &expr, const std::string &name) {
  for (ast::ListField &field : expr.list_fields) {
    if (field.name == name) {
      return &field;
    }
  }
  return nullptr;
}

std::unique_ptr<Node> make_node(const std::string &kind,
                                const lexer::Span &span) {
  return ast::make_expr(kind, span);
}

bool same_span(const lexer::Span &left, const lexer::Span &right) {
  return left.start.offset == right.start.offset &&
         left.end.offset == right.end.offset && left.file == right.file;
}

std::string procedure_name_for_owner(const std::string &name) {
  return name.empty() ? "__module_init__" : name;
}

bool binding_has_slot(const binder::Binding &binding) {
  return binding.kind == "local" || binding.kind == "import_alias" ||
         binding.kind == "placeholder";
}

bool binding_is_property(const binder::Binding &binding) {
  return binding.role == "property" || binding.role == "class_property";
}

bool binding_is_member(const binder::Binding &binding) {
  return binding.role == "method" || binding.role == "class_method" ||
         binding.role == "property" || binding.role == "class_property";
}

bool ast_is_property_decl(const ast::Expr &item) {
  return item.kind == "AstPropDef" || item.kind == "AstClassPropDef" ||
         item.kind == "AstAttrDef";
}

bool ast_is_class_property_decl(const ast::Expr &item) {
  return item.kind == "AstClassPropDef";
}

bool signature_param_has_auto_assign(const binder::ParamDescriptor &param) {
  return param.auto_assign_kind == "@" || param.auto_assign_kind == "@@";
}

std::string compound_assignment_binary_op(const std::string &op) {
  if (op == "+=") {
    return "+";
  }
  if (op == "-=") {
    return "-";
  }
  if (op == "*=") {
    return "*";
  }
  if (op == "/=") {
    return "/";
  }
  if (op == "//=") {
    return "//";
  }
  if (op == "%=") {
    return "%";
  }
  return "";
}

std::unique_ptr<Node> clone_node(const ast::Expr &expr) {
  auto copy = make_node(expr.kind, expr.span);
  for (const ast::StringField &field : expr.string_fields) {
    copy->string_field(field.name, field.value);
  }
  for (const ast::BoolField &field : expr.bool_fields) {
    copy->bool_field(field.name, field.value);
  }
  for (const ast::NodeField &field : expr.node_fields) {
    if (field.value) {
      copy->node_field(field.name, clone_node(*field.value));
    }
  }
  for (const ast::ListField &field : expr.list_fields) {
    std::vector<std::unique_ptr<Node>> values;
    values.reserve(field.values.size());
    for (const std::unique_ptr<ast::Expr> &value : field.values) {
      values.push_back(clone_node(*value));
    }
    copy->list_field(field.name, std::move(values));
  }
  return copy;
}

std::vector<std::unique_ptr<Node>>
clone_node_list(const std::vector<std::unique_ptr<Node>> &nodes) {
  std::vector<std::unique_ptr<Node>> copies;
  copies.reserve(nodes.size());
  for (const std::unique_ptr<Node> &node : nodes) {
    if (node != nullptr) {
      copies.push_back(clone_node(*node));
    }
  }
  return copies;
}

std::string unquote_string_literal(const std::string &value) {
  if (value.size() >= 2) {
    const char quote = value.front();
    if ((quote == '"' || quote == '\'') && value.back() == quote) {
      return value.substr(1, value.size() - 2);
    }
  }
  return value;
}

std::string static_string_literal_value(const ast::Expr &expr, bool *ok) {
  if (expr.kind == "AstLiteral" && string_value(expr, "token") == "STRING") {
    *ok = true;
    return unquote_string_literal(string_value(expr, "value"));
  }
  if (expr.kind != "AstStringLiteral" || bool_value(expr, "interpolation")) {
    *ok = false;
    return "";
  }
  std::string value;
  if (const ast::ListField *parts = list_field(expr, "parts")) {
    for (const std::unique_ptr<ast::Expr> &part : parts->values) {
      if (part == nullptr ||
          (part->kind != "AstStringText" && part->kind != "AstStringEscape")) {
        *ok = false;
        return "";
      }
      value += string_value(*part, "value");
    }
  }
  *ok = true;
  return value;
}

void append_node_json(std::ostringstream &out, const ast::Expr &expr) {
  out << "{\"kind\":\"" << json_escape(expr.kind) << "\",\"span\":";
  append_span_json(out, expr.span);
  for (const ast::StringField &field : expr.string_fields) {
    out << ",\"" << json_escape(field.name) << "\":\""
        << json_escape(field.value) << "\"";
  }
  for (const ast::BoolField &field : expr.bool_fields) {
    out << ",\"" << json_escape(field.name)
        << "\":" << (field.value ? "true" : "false");
  }
  for (const ast::NodeField &field : expr.node_fields) {
    out << ",\"" << json_escape(field.name) << "\":";
    if (field.value) {
      append_node_json(out, *field.value);
    } else {
      out << "null";
    }
  }
  for (const ast::ListField &field : expr.list_fields) {
    out << ",\"" << json_escape(field.name) << "\":[";
    for (std::size_t i = 0; i < field.values.size(); ++i) {
      if (i != 0) {
        out << ",";
      }
      append_node_json(out, *field.values[i]);
    }
    out << "]";
  }
  out << "}";
}

class Lowerer {
public:
  Lowerer(const std::vector<std::unique_ptr<ast::Expr>> &items,
          const std::string &module_name, const binder::BindGraph &graph,
          const NotebookLoweringOptions *notebook_options = nullptr)
      : items_(items), module_name_(module_name), graph_(graph),
        notebook_options_(notebook_options) {
    for (const binder::Binding &binding : graph_.bindings) {
      bindings_by_id_.emplace(binding.id, &binding);
    }
    for (const binder::Reference &ref : graph_.references) {
      refs_by_key_.emplace(RefKey{ref.scope_index, ref.span.start.offset,
                                  ref.span.end.offset, ref.name, ref.context,
                                  ref.ref_kind, ref.span.file},
                           &ref);
      refs_by_key_.emplace(RefKey{-1, ref.span.start.offset,
                                  ref.span.end.offset, ref.name, ref.context,
                                  ref.ref_kind, ref.span.file},
                           &ref);
      refs_by_scope_[ref.scope_index].push_back(&ref);
    }
    for (const binder::Signature &signature : graph_.signatures) {
      signatures_by_scope_.emplace(signature.scope_index, &signature);
    }
    for (std::size_t i = 0; i < graph_.scopes.size(); ++i) {
      const binder::Scope &scope = graph_.scopes[i];
      if (scope.kind != "block" || scope.parent_index < 0) {
        continue;
      }
      block_children_by_scope_[scope.parent_index].push_back(
          static_cast<int>(i));
    }
  }

  Program lower() {
    Program program;
    const int module_scope = find_scope_index("module", module_span(), "");
    const std::string module_proc =
        lower_module_procedure(module_scope, collect_module_exec_items());
    module_procedure_id_ = module_proc;
    std::vector<std::unique_ptr<Node>> module_items = lower_module_items();
    materialize_module_function_bindings(module_proc, module_items);
    materialize_foreign_imports(module_proc);

    auto root = make_node("HModule", module_span());
    root->string_field("module_name", module_name_);
    root->string_field("init", module_proc);
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (item->kind != "AstNumericProfile") {
        continue;
      }
      for (const ast::StringField &field : item->string_fields) {
        if (field.name == "int_type") {
          root->string_field("numeric_int", field.value);
        } else if (field.name == "overflow") {
          root->string_field("numeric_overflow", field.value);
        }
      }
      break;
    }
    root->list_field("imports", lower_imports());
    root->list_field("exports", lower_exports());
    root->list_field("items", std::move(module_items));
    program.root = std::move(root);
    program.procedures = std::move(procedures_);
    return program;
  }

  NotebookLoweringResult lower_notebook() {
    NotebookLoweringResult result;
    validate_notebook_items(&result.diagnostics);
    if (!result.diagnostics.empty()) {
      return result;
    }

    const int module_scope = find_scope_index("module", module_span(), "");
    const std::string procedure_id = lower_module_procedure(
        module_scope, collect_module_exec_items(), "notebook_cell");
    module_procedure_id_ = procedure_id;
    materialize_foreign_imports(procedure_id);
    for (Procedure &procedure : procedures_) {
      if (procedure.id == procedure_id) {
        result.procedure = std::make_unique<Procedure>(std::move(procedure));
      } else {
        result.blocks.push_back(std::move(procedure));
      }
    }
    if (result.procedure == nullptr) {
      result.diagnostics.push_back({"NB1001", "error", "hir",
                                    "failed to lower notebook cell",
                                    module_span()});
    }
    return result;
  }

private:
  struct ProcedureContext {
    int scope_index = -1;
    std::size_t procedure_index = 0;
    int next_slot = 0;
    int next_temp_id = 0;
    bool has_object_receiver = false;
    std::map<std::string, std::string> slot_by_binding_id;
    std::map<std::string, std::string> capture_slot_by_binding_id;
  };

  const std::vector<std::unique_ptr<ast::Expr>> &items_;
  std::string module_name_;
  const binder::BindGraph &graph_;
  const NotebookLoweringOptions *notebook_options_ = nullptr;
  std::vector<Procedure> procedures_;
  std::map<std::string, const binder::Binding *> bindings_by_id_;
  std::map<RefKey, const binder::Reference *> refs_by_key_;
  std::map<int, std::vector<const binder::Reference *>> refs_by_scope_;
  std::map<int, std::vector<int>> block_children_by_scope_;
  std::map<int, std::vector<const binder::Binding *>> capture_bindings_cache_;
  std::map<int, const binder::Signature *> signatures_by_scope_;
  std::map<ScopeLookupKey, std::size_t> scope_lookup_cursors_;
  ProcedureContext *current_proc_ = nullptr;
  std::string module_procedure_id_;

  lexer::Span module_span() const {
    if (items_.empty()) {
      return lexer::Span{};
    }
    return ast::join_spans(items_.front()->span, items_.back()->span);
  }

  void
  validate_notebook_items(std::vector<lexer::Diagnostic> *diagnostics) const {
    if (diagnostics == nullptr) {
      return;
    }
    const std::map<std::string, std::string> unsupported = {
        {"AstAttrDef", "attribute declarations"},
        {"AstClassDef", "class declarations"},
        {"AstClassMethodDef", "class method declarations"},
        {"AstClassPropDef", "class property declarations"},
        {"AstClauseDef", "clause declarations"},
        {"AstDefStmt", "function declarations"},
        {"AstExportStmt", "export declarations"},
        {"AstMixinDef", "mixin declarations"},
        {"AstNumericProfile", "numeric profile declarations"},
        {"AstPackageDecl", "package declarations"},
        {"AstPropDef", "property declarations"}};
    std::function<void(const ast::Expr &)> visit = [&](const ast::Expr &expr) {
      if (expr.kind == "AstBlock" && bool_value(expr, "lambda_literal")) {
        diagnostics->push_back({"NB1002", "error", "hir",
            "standalone lambda literals are not supported in notebook cells", expr.span});
        return;
      }
      if (expr.kind == "AstImportStmt") {
        // Imports resolve only against native constants or the exact public
        // export map of the environment image prepared by the host.
        const auto module = graph_.import_aliases.resolve(string_value(expr, "module_path"));
        const auto provider = foreign_provider(module);
        if (!provider.empty()) {
          const auto factory = string_value(expr, "import_kind") == "module" ? "import_module" : "import_name";
          if (!notebook_export_path(provider, factory).empty()) return;
        }
        if (notebook_options_ && notebook_options_->import_paths &&
            notebook_options_->import_paths->count(module)) {
          if (string_value(expr, "import_kind") == "module") return;
          if (const auto *names = list_field(expr, "names")) {
            for (const auto &name : names->values) {
              const auto imported = string_value(*name, "source_name");
              if (notebook_export_path(module, imported).empty())
                diagnostics->push_back({"NB1008", "error", "hir",
                    "module '" + module + "' has no public export '" + imported + "'", name->span});
            }
            return;
          }
        }
        bool found = false;
        bool resolved_imports = true;
        for (const auto &binding : graph_.bindings) {
          if (binding.kind != "import_alias" ||
              binding.span.start.offset < expr.span.start.offset ||
              binding.span.end.offset > expr.span.end.offset) continue;
          found = true;
          resolved_imports = resolved_imports &&
              (!import_alias_constant_path(binding).empty() || notebook_module_import(binding));
        }
        if (found && resolved_imports) return;
        std::string message;
        if (string_value(expr, "import_kind") == "module") {
          message = "cannot resolve module import '" + module +
              "' in the notebook environment; add its package to project "
              "dependencies. To import a class or function, use "
              "'from <module> import <name>'";
        } else {
          std::string imported_names;
          if (const auto *names = list_field(expr, "names")) {
            for (const auto &name : names->values) {
              if (!imported_names.empty()) imported_names += ", ";
              imported_names += string_value(*name, "source_name");
            }
          }
          message = "cannot resolve import of '" + imported_names +
              "' from module '" + module +
              "' in the notebook environment; check the module's public "
              "exports and project dependencies";
        }
        diagnostics->push_back({"NB1008", "error", "hir", message, expr.span});
        return;
      }
      if (expr.kind == "AstName" && notebook_namespace_binding(expr)) {
        diagnostics->push_back({"NB1008", "error", "hir", "a module namespace is not a runtime value; use module.export or from-import", expr.span});
        return;
      }
      if (const auto restriction = unsupported.find(expr.kind);
          restriction != unsupported.end()) {
        std::string message = restriction->second +
            " are not supported in notebook cells; move the declaration to "
            "a project module";
        if (expr.kind == "AstClassDef") {
          message = "class declaration '" + string_value(expr, "name") +
              "' is not supported in notebook cells; define the class in a "
              "project module. Creating instances in cells is supported";
        }
        diagnostics->push_back(
            {"NB1002", "error", "hir", message, expr.span});
        return;
      }
      if (expr.kind == "AstIvar" || expr.kind == "AstCvar" ||
          expr.kind == "AstPatternAssign") {
        diagnostics->push_back(
            {"NB1006", "error", "hir",
             "only simple name assignments are supported in notebook cells",
             expr.span});
        return;
      }
      if (expr.kind == "AstAssign") {
        const ast::Expr *left = node_field(expr, "left");
        if (left == nullptr || left->kind != "AstName") {
          diagnostics->push_back(
              {"NB1006", "error", "hir",
               "only simple name assignments are supported in notebook cells",
               expr.span});
          return;
        }
      }
      for (const ast::NodeField &field : expr.node_fields) {
        if (field.value != nullptr) {
          visit(*field.value);
        }
      }
      for (const ast::ListField &field : expr.list_fields) {
        for (const std::unique_ptr<ast::Expr> &value : field.values) {
          if (value != nullptr) {
            visit(*value);
          }
        }
      }
    };
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (item != nullptr) {
        visit(*item);
      }
    }
  }

  int find_scope_index(const std::string &kind, const lexer::Span &span,
                       const std::string &owner) const {
    for (std::size_t i = 0; i < graph_.scopes.size(); ++i) {
      const binder::Scope &scope = graph_.scopes[i];
      if (scope.kind == kind && scope.owner == owner &&
          same_span(scope.span, span)) {
        return static_cast<int>(i);
      }
    }
    for (std::size_t i = 0; i < graph_.scopes.size(); ++i) {
      const binder::Scope &scope = graph_.scopes[i];
      if (scope.kind == kind && same_span(scope.span, span)) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }

  int find_next_scope_index(const std::string &kind, const lexer::Span &span,
                            const std::string &owner) {
    ScopeLookupKey key{kind, owner, span.file, span.start.offset,
                       span.end.offset};
    std::size_t &cursor = scope_lookup_cursors_[key];
    std::size_t seen = 0;
    for (std::size_t i = 0; i < graph_.scopes.size(); ++i) {
      const binder::Scope &scope = graph_.scopes[i];
      if (scope.kind == kind && scope.owner == owner &&
          same_span(scope.span, span)) {
        if (seen == cursor) {
          ++cursor;
          return static_cast<int>(i);
        }
        ++seen;
      }
    }
    return find_scope_index(kind, span, owner);
  }

  const binder::Signature *signature_for_scope(int scope_index) const {
    const auto found = signatures_by_scope_.find(scope_index);
    return found == signatures_by_scope_.end() ? nullptr : found->second;
  }

  bool scope_is_within(int scope_index, int ancestor_scope_index) const {
    int current = scope_index;
    while (current >= 0) {
      if (current == ancestor_scope_index) {
        return true;
      }
      current = graph_.scopes[current].parent_index;
    }
    return false;
  }

  bool scope_has_object_receiver(int scope_index) const {
    for (int current = scope_index; current >= 0;
         current = graph_.scopes[current].parent_index) {
      const std::string &kind = graph_.scopes[current].kind;
      if (kind == "class" || kind == "mixin") {
        return true;
      }
      if (kind == "module") {
        return false;
      }
    }
    return false;
  }

  static bool binding_less(const binder::Binding *left,
                           const binder::Binding *right) {
    if (left->span.start.offset != right->span.start.offset) {
      return left->span.start.offset < right->span.start.offset;
    }
    if (left->span.end.offset != right->span.end.offset) {
      return left->span.end.offset < right->span.end.offset;
    }
    if (left->name != right->name) {
      return left->name < right->name;
    }
    return left->id < right->id;
  }

  const std::vector<const binder::Binding *> &
  capture_bindings_for_scope(int scope_index) {
    const auto cached = capture_bindings_cache_.find(scope_index);
    if (cached != capture_bindings_cache_.end()) {
      return cached->second;
    }

    std::vector<const binder::Binding *> captures;
    std::set<std::string> seen;
    auto add_capture = [&](const binder::Binding *binding) {
      if (binding == nullptr || !binding_has_slot(*binding)) {
        return;
      }
      // Import aliases that resolve to a runtime constant path (e.g. `task`,
      // `sync.Channel`) are loaded via HLoadConst everywhere, including inside
      // closures, so they never need to be captured as upvalues. Their
      // import-alias local slot is never stored, so capturing one would emit a
      // MakeClosure that reads an uninitialized register and trip the bytecode
      // verifier (BC1313).
      if (binding->kind == "import_alias" &&
          (!import_alias_constant_path(*binding).empty() || notebook_module_import(*binding))) {
        return;
      }
      if (scope_is_within(binding->scope_index, scope_index)) {
        return;
      }
      if (!seen.insert(binding->id).second) {
        return;
      }
      captures.push_back(binding);
    };

    const auto refs_found = refs_by_scope_.find(scope_index);
    if (refs_found != refs_by_scope_.end()) {
      for (const binder::Reference *ref : refs_found->second) {
        if (ref == nullptr || !ref->resolved) {
          continue;
        }
        add_capture(binding_for_id(ref->binding_id));
      }
    }

    const auto children_found = block_children_by_scope_.find(scope_index);
    if (children_found != block_children_by_scope_.end()) {
      for (int child_scope_index : children_found->second) {
        for (const binder::Binding *binding :
             capture_bindings_for_scope(child_scope_index)) {
          add_capture(binding);
        }
      }
    }

    std::sort(captures.begin(), captures.end(), binding_less);
    return capture_bindings_cache_.emplace(scope_index, std::move(captures))
        .first->second;
  }

  std::vector<CapturePlan> build_capture_plans(int scope_index) const {
    std::vector<CapturePlan> plans;
    if (current_proc_ == nullptr) {
      return plans;
    }
    const auto found = capture_bindings_cache_.find(scope_index);
    if (found == capture_bindings_cache_.end()) {
      return plans;
    }
    for (const binder::Binding *binding : found->second) {
      if (binding == nullptr) {
        continue;
      }
      std::string source_kind;
      std::string source_slot = slot_for_binding(binding->id);
      if (!source_slot.empty()) {
        source_kind = "local";
      } else {
        source_slot = capture_slot_for_binding(binding->id);
        if (!source_slot.empty()) {
          source_kind = "capture";
        }
      }
      if (source_slot.empty()) {
        continue;
      }
      plans.push_back(CapturePlan{binding, "u" + std::to_string(plans.size()),
                                  source_kind, source_slot});
    }
    return plans;
  }

  std::vector<const ast::Expr *> collect_module_exec_items() const {
    std::vector<const ast::Expr *> values;
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (!is_module_exec_item(*item)) {
        continue;
      }
      values.push_back(item.get());
    }
    return values;
  }

  bool is_module_exec_item(const ast::Expr &item) const {
    return item.kind != "AstPackageDecl" && item.kind != "AstImportStmt" &&
           item.kind != "AstExportStmt" && item.kind != "AstClassDef" &&
           item.kind != "AstMixinDef" && item.kind != "AstDefStmt" &&
           item.kind != "AstClassMethodDef" && item.kind != "AstClauseDef" &&
           item.kind != "AstNumericProfile" && !ast_is_property_decl(item);
  }

  bool is_module_callable_decl(const ast::Expr &item) const {
    return item.kind == "AstDefStmt" || item.kind == "AstClauseDef" ||
           item.kind == "AstPropDef";
  }

  Procedure *mutable_procedure_by_id(const std::string &id) {
    for (Procedure &procedure : procedures_) {
      if (procedure.id == id) {
        return &procedure;
      }
    }
    return nullptr;
  }

  std::string module_local_slot_for_decl(const Procedure &procedure,
                                         const ast::Expr &item) const {
    const std::string name = string_value(item, "name");
    for (const ProcedureLocal &local : procedure.locals) {
      if (local.name == name &&
          (local.role == "function" || local.role == "property") &&
          same_span(local.span, item.span)) {
        return local.slot;
      }
    }
    return "";
  }

  std::string
  module_local_slot_for_binding(const binder::Binding &binding) const {
    for (const Procedure &procedure : procedures_) {
      if (procedure.id != module_procedure_id_) {
        continue;
      }
      for (const ProcedureLocal &local : procedure.locals) {
        if (local.name == binding.name && same_span(local.span, binding.span)) {
          return local.slot;
        }
      }
    }
    return "";
  }

  std::string current_local_slot_for_decl(const ast::Expr &item) const {
    if (current_proc_ == nullptr) {
      return "";
    }
    const Procedure &procedure = procedures_[current_proc_->procedure_index];
    const std::string name = string_value(item, "name");
    for (const ProcedureLocal &local : procedure.locals) {
      if (local.name == name && same_span(local.span, item.span)) {
        return local.slot;
      }
    }
    return "";
  }

  std::vector<CapturePlan> build_module_method_capture_plans(int scope_index) {
    std::vector<CapturePlan> plans;
    if (scope_index < 0) {
      return plans;
    }
    const std::vector<const binder::Binding *> &captures =
        capture_bindings_for_scope(scope_index);
    for (const binder::Binding *binding : captures) {
      if (binding == nullptr) {
        continue;
      }
      const std::string source_slot = module_local_slot_for_binding(*binding);
      if (source_slot.empty()) {
        continue;
      }
      plans.push_back(CapturePlan{binding, "u" + std::to_string(plans.size()),
                                  "local", source_slot});
    }
    return plans;
  }

  std::string procedure_id_for_module_decl(
      const ast::Expr &item,
      const std::vector<std::unique_ptr<Node>> &module_items) const {
    const std::string name = string_value(item, "name");
    for (const std::unique_ptr<Node> &module_item : module_items) {
      if (module_item == nullptr || module_item->kind != "HMethod" ||
          string_value(*module_item, "name") != name ||
          !same_span(module_item->span, item.span)) {
        continue;
      }
      return string_value(*module_item, "procedure");
    }
    return "";
  }

  std::vector<std::unique_ptr<Node>>
  build_capture_nodes_for_procedure(const std::string &procedure_id) const {
    std::vector<std::unique_ptr<Node>> nodes;
    for (const Procedure &procedure : procedures_) {
      if (procedure.id != procedure_id) {
        continue;
      }
      for (const ProcedureCapture &capture : procedure.captures) {
        auto node = make_node("HCapture", capture.span);
        node->string_field("slot", capture.slot);
        node->string_field("name", capture.name);
        node->string_field("source_kind", capture.source_kind);
        node->string_field("source_slot", capture.source_slot);
        node->string_field("source_name", capture.source_name);
        nodes.push_back(std::move(node));
      }
      break;
    }
    return nodes;
  }

  std::unique_ptr<Node>
  make_function_binding_init(const ast::Expr &item, const std::string &slot,
                             const std::string &procedure_id) {
    auto closure = make_node("HClosure", item.span);
    closure->string_field("procedure", procedure_id);
    closure->list_field("captures",
                        build_capture_nodes_for_procedure(procedure_id));

    auto store = make_node("HStoreLocal", item.span);
    store->string_field("slot", slot);
    store->node_field("expr", std::move(closure));
    return store;
  }

  std::unique_ptr<Node> lower_local_property_decl(const ast::Expr &item) {
    const int scope_index =
        find_scope_index("property", item.span, string_value(item, "name"));
    const binder::Signature *signature = signature_for_scope(scope_index);
    std::vector<const ast::Expr *> body_items;
    if (const ast::ListField *body = list_field(item, "getter_body")) {
      for (const std::unique_ptr<ast::Expr> &stmt : body->values) {
        body_items.push_back(stmt.get());
      }
    }

    std::vector<CapturePlan> capture_plans;
    if (scope_index >= 0) {
      capture_bindings_for_scope(scope_index);
      capture_plans = build_capture_plans(scope_index);
    }
    const std::string procedure_id =
        lower_procedure(scope_index, string_value(item, "name"), "property",
                        procedure_name_for_owner(string_value(item, "name")),
                        signature, body_items, item.span, capture_plans);
    const std::string slot = current_local_slot_for_decl(item);
    auto seq = make_node("HSeq", item.span);
    std::vector<std::unique_ptr<Node>> items;
    if (!slot.empty()) {
      items.push_back(make_function_binding_init(item, slot, procedure_id));
    }
    items.push_back(make_null_last_set(item.span));
    seq->list_field("items", std::move(items));
    return seq;
  }

  std::unique_ptr<Node> make_null_last_set(const lexer::Span &span) {
    auto node = make_node("HLastSet", span);
    node->node_field("expr", make_null_const(span));
    return node;
  }

  void materialize_module_function_bindings(
      const std::string &module_proc,
      const std::vector<std::unique_ptr<Node>> &module_items) {
    Procedure *procedure = mutable_procedure_by_id(module_proc);
    if (procedure == nullptr || procedure->body == nullptr) {
      return;
    }
    ast::ListField *items = mutable_list_field(*procedure->body, "items");
    if (items == nullptr) {
      return;
    }

    std::vector<std::unique_ptr<Node>> lowered_exec_items =
        std::move(items->values);
    std::vector<std::unique_ptr<Node>> reordered;

    // Pre-declare every module function slot (initialized to null) before any
    // function closure is built below. A module function whose body references
    // a function defined later captures that later function's slot as an
    // upvalue when its closure is created; without a prior definite store the
    // capture would read an uninitialized register (verifier BC1313), which
    // barred forward references and mutual recursion between module-level
    // functions. Upvalues are shared cells, so storing the real closure in the
    // main pass below updates the captured upvalue, and the reference resolves
    // to the real function at call time.
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (item == nullptr || !is_module_callable_decl(*item)) {
        continue;
      }
      const std::string slot = module_local_slot_for_decl(*procedure, *item);
      if (slot.empty()) {
        continue;
      }
      auto store = make_node("HStoreLocal", item->span);
      store->string_field("slot", slot);
      store->node_field("expr", make_null_const(item->span));
      reordered.push_back(std::move(store));
    }

    std::size_t exec_index = 0;
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (item == nullptr) {
        continue;
      }
      if (is_module_callable_decl(*item)) {
        const std::string slot = module_local_slot_for_decl(*procedure, *item);
        const std::string procedure_id =
            procedure_id_for_module_decl(*item, module_items);
        if (!slot.empty() && !procedure_id.empty()) {
          reordered.push_back(
              make_function_binding_init(*item, slot, procedure_id));
          reordered.push_back(make_null_last_set(item->span));
        }
        continue;
      }
      if (!is_module_exec_item(*item)) {
        continue;
      }
      if (exec_index < lowered_exec_items.size()) {
        reordered.push_back(std::move(lowered_exec_items[exec_index++]));
      }
    }
    while (exec_index < lowered_exec_items.size()) {
      reordered.push_back(std::move(lowered_exec_items[exec_index++]));
    }
    items->values = std::move(reordered);
  }

  // Foreign imports depend on the bridge package, not on a Sputnik module
  // named after the foreign library. Their immutable binder slots are filled
  // during module initialization before user closures capture them.
  static std::string foreign_provider(const std::string &path) {
    return sputnik::frontend::foreign_import_provider(path);
  }

  void materialize_foreign_imports(const std::string &module_proc) {
    auto *procedure = mutable_procedure_by_id(module_proc);
    if (!procedure || !procedure->body) return;
    auto *body = mutable_list_field(*procedure->body, "items");
    if (!body) return;
    std::vector<std::unique_ptr<Node>> initializers;
    for (const auto &binding : graph_.bindings) {
      if (binding.kind != "import_alias") continue;
      const auto colon = binding.source.find(':');
      const std::string path = binding.source.substr(0, colon);
      const auto provider = foreign_provider(path);
      if (provider.empty()) continue;
      const std::string slot = module_local_slot_for_binding(binding);
      if (slot.empty()) continue;
      const auto factory = colon == std::string::npos ? "import_module" : "import_name";
      auto receiver = make_node("HLoadConst", binding.span);
      receiver->string_field("path", notebook_options_ ? notebook_export_path(provider, factory) : provider);
      auto call = make_node(notebook_options_ ? "HCall" : "HSend", binding.span);
      call->node_field(notebook_options_ ? "callable" : "receiver", std::move(receiver));
      if (!notebook_options_) {
        call->string_field("selector", factory);
        call->bool_field("property_access", false);
      }
      std::vector<std::unique_ptr<Node>> args;
      auto text = [&](const std::string &value) {
        auto node = make_node("HConstStr", binding.span);
        node->string_field("value", value);
        return node;
      };
      args.push_back(text(path.substr(provider.size() + 1)));
      if (colon != std::string::npos)
        args.push_back(text(binding.source.substr(colon + 1)));
      call->list_field("pos_args", std::move(args));
      call->list_field("kw_args", {});
      auto store = make_node("HStoreLocal", binding.span);
      store->string_field("slot", slot);
      store->bool_field("import_init", true);
      store->node_field("expr", std::move(call));
      initializers.push_back(std::move(store));
    }
    for (auto &item : body->values) initializers.push_back(std::move(item));
    body->values = std::move(initializers);
  }

  std::vector<std::unique_ptr<Node>> lower_imports() {
    std::vector<std::unique_ptr<Node>> nodes;
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (item->kind != "AstImportStmt") {
        continue;
      }
      const std::string import_kind = string_value(*item, "import_kind");
      const auto module = graph_.import_aliases.resolve(string_value(*item, "module_path"));
      const auto provider = foreign_provider(module);
      if (!provider.empty()) {
        auto node = make_node("HImportForeign", item->span);
        node->string_field("module_id", provider);
        nodes.push_back(std::move(node));
        continue;
      }
      if (import_kind == "module") {
        auto node = make_node("HImportModule", item->span);
        node->string_field("module_id", module);
        node->string_field("redirect_path", string_value(*item, "alias"));
        node->string_field("redirect_target", string_value(*item, "module_path"));
        node->string_field("local_name", last_path_segment(string_value(*item, "alias")));
        if (string_value(*item, "alias").empty()) {
          node->string_field("local_name", last_path_segment(string_value(
                                               *item, "module_path")));
        }
        nodes.push_back(std::move(node));
        continue;
      }
      auto node = make_node("HImportNames", item->span);
      node->string_field("module_id", module);
      std::vector<std::unique_ptr<Node>> names;
      if (const ast::ListField *list = list_field(*item, "names")) {
        for (const std::unique_ptr<ast::Expr> &name : list->values) {
          auto name_node = make_node("HImportName", name->span);
          name_node->string_field("source_name",
                                  string_value(*name, "source_name"));
          name_node->string_field("local_name",
                                  string_value(*name, "local_name"));
          names.push_back(std::move(name_node));
        }
      }
      node->list_field("names", std::move(names));
      nodes.push_back(std::move(node));
    }
    return nodes;
  }

  std::vector<std::unique_ptr<Node>> lower_exports() {
    std::vector<std::unique_ptr<Node>> nodes;
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (item->kind != "AstExportStmt") {
        continue;
      }
      const ast::ListField *list = list_field(*item, "items");
      if (list == nullptr) {
        continue;
      }
      for (const std::unique_ptr<ast::Expr> &export_item : list->values) {
        auto node = make_node("HExport", export_item->span);
        node->string_field("local_name",
                           string_value(*export_item, "local_name"));
        node->string_field("public_name",
                           string_value(*export_item, "public_name"));
        nodes.push_back(std::move(node));
      }
    }
    return nodes;
  }

  std::vector<std::unique_ptr<Node>> lower_module_items() {
    std::vector<std::unique_ptr<Node>> nodes;
    for (const std::unique_ptr<ast::Expr> &item : items_) {
      if (item->kind == "AstClassDef" || item->kind == "AstMixinDef" ||
          item->kind == "AstDefStmt" || item->kind == "AstClassMethodDef" ||
          item->kind == "AstClauseDef" || ast_is_property_decl(*item)) {
        append_lowered_item_decls(&nodes, *item, "module");
      }
    }
    return nodes;
  }

  void append_lowered_item_decls(std::vector<std::unique_ptr<Node>> *nodes,
                                 const ast::Expr &item,
                                 const std::string &dispatch_side) {
    if (nodes == nullptr) {
      return;
    }
    std::vector<std::unique_ptr<Node>> lowered =
        lower_item_decl_list(item, dispatch_side);
    for (std::unique_ptr<Node> &node : lowered) {
      nodes->push_back(std::move(node));
    }
  }

  std::vector<std::unique_ptr<Node>>
  lower_item_decl_list(const ast::Expr &item,
                       const std::string &dispatch_side) {
    std::vector<std::unique_ptr<Node>> nodes;
    if (ast_is_property_decl(item)) {
      const std::string method_dispatch_side =
          ast_is_class_property_decl(item) ? "class" : dispatch_side;
      if (bool_value(item, "has_getter")) {
        nodes.push_back(
            lower_property_accessor_decl(item, method_dispatch_side, false));
      }
      if (bool_value(item, "has_setter")) {
        nodes.push_back(
            lower_property_accessor_decl(item, method_dispatch_side, true));
      }
      if (nodes.empty()) {
        auto unsupported = make_node("HUnsupported", item.span);
        unsupported->string_field("source_kind", item.kind);
        nodes.push_back(std::move(unsupported));
      }
      return nodes;
    }
    nodes.push_back(lower_item_decl(item, dispatch_side));
    return nodes;
  }

  std::unique_ptr<Node> lower_item_decl(const ast::Expr &item,
                                        const std::string &dispatch_side) {
    if (item.kind == "AstClassDef") {
      return lower_class_like(item, "HClass");
    }
    if (item.kind == "AstMixinDef") {
      return lower_class_like(item, "HMixin");
    }
    if (item.kind == "AstDefStmt" || item.kind == "AstClassMethodDef") {
      const std::string method_dispatch_side =
          item.kind == "AstClassMethodDef" ? "class" : dispatch_side;
      return lower_method_decl(item, method_dispatch_side);
    }
    if (item.kind == "AstClauseDef") {
      return lower_clause_method_decl(item, dispatch_side);
    }
    if (item.kind == "AstIncludeStmt") {
      return lower_include_like(item, "HInclude");
    }
    if (item.kind == "AstExtendStmt") {
      return lower_include_like(item, "HExtend");
    }
    return lower_stmt(item);
  }

  std::unique_ptr<Node> lower_class_like(const ast::Expr &item,
                                         const std::string &kind) {
    auto node = make_node(kind, item.span);
    node->string_field("name", string_value(item, "name"));
    if (!string_value(item, "superclass").empty()) {
      node->string_field("superclass", string_value(item, "superclass"));
    }
    // Carry the `native class` tag + ownership to the emitter so it can map
    // (tag, selector) -> logical symbol for foreign-handle method dispatch and
    // construction routing (native-packages 5c-ii).
    if (bool_value(item, "is_native")) {
      node->bool_field("is_native", true);
      node->string_field("native_binding",
                         string_value(item, "native_binding"));
      node->string_field("ownership", string_value(item, "ownership"));
    }
    std::vector<std::unique_ptr<Node>> body;
    if (const ast::ListField *items = list_field(item, "body")) {
      const std::string dispatch_side =
          kind == "HClass" ? "instance" : "instance";
      for (const std::unique_ptr<ast::Expr> &child : items->values) {
        append_lowered_item_decls(&body, *child, dispatch_side);
      }
    }
    node->list_field("body", std::move(body));
    return node;
  }

  std::unique_ptr<Node> lower_include_like(const ast::Expr &item,
                                           const std::string &kind) {
    auto node = make_node(kind, item.span);
    std::vector<std::unique_ptr<Node>> paths;
    if (const ast::ListField *list = list_field(item, "paths")) {
      for (const std::unique_ptr<ast::Expr> &path : list->values) {
        auto path_node = make_node("HPath", path->span);
        path_node->string_field("path", string_value(*path, "path"));
        paths.push_back(std::move(path_node));
      }
    }
    node->list_field("paths", std::move(paths));
    return node;
  }

  std::unique_ptr<Node>
  lower_property_accessor_decl(const ast::Expr &item,
                               const std::string &dispatch_side, bool setter) {
    const bool class_property = ast_is_class_property_decl(item);
    const std::string base_name = string_value(item, "name");
    const std::string selector = setter ? base_name + "=" : base_name;
    const std::string scope_kind =
        setter ? (class_property ? "class_property_setter" : "property_setter")
               : (class_property ? "class_property" : "property");
    const int scope_index = find_scope_index(scope_kind, item.span, selector);
    const binder::Signature *signature = signature_for_scope(scope_index);

    auto node = make_node("HMethod", item.span);
    node->string_field("name", selector);
    node->string_field("dispatch_side", dispatch_side);
    if (setter) {
      node->bool_field("property_setter", true);
    } else {
      node->bool_field("property_getter", true);
      if (item.kind == "AstAttrDef") {
        // `attr` synthesizes a direct ivar reader. Keep that provenance so the
        // VM can recognize the strictly mechanical getter without treating
        // arbitrary user-defined properties as interchangeable.
        node->bool_field("attr_reader", true);
      }
    }
    node->list_field("auto_assign", build_auto_assign_nodes(signature));
    std::unique_ptr<Node> signature_node =
        build_signature_node(signature, item.span);
    if (scope_index >= 0) {
      const ast::ListField *body =
          list_field(item, setter ? "setter_body" : "getter_body");
      std::vector<const ast::Expr *> body_items;
      if (body != nullptr) {
        for (const std::unique_ptr<ast::Expr> &stmt : body->values) {
          body_items.push_back(stmt.get());
        }
      }
      std::vector<CapturePlan> capture_plans;
      if (dispatch_side == "module") {
        capture_plans = build_module_method_capture_plans(scope_index);
      }
      const std::string procedure_id = lower_procedure(
          scope_index, selector, setter ? "property_setter" : "property",
          procedure_name_for_owner(selector), signature, body_items, item.span,
          capture_plans, nullptr,
          setter ? node_field(item, "setter_signature") : nullptr);
      node->string_field("procedure", procedure_id);
      for (const Procedure &procedure : procedures_) {
        if (procedure.id == procedure_id && procedure.signature != nullptr) {
          signature_node = clone_node(*procedure.signature);
          break;
        }
      }
    }
    node->node_field("signature", std::move(signature_node));
    return node;
  }

  std::unique_ptr<Node> lower_method_decl(const ast::Expr &item,
                                          const std::string &dispatch_side,
                                          bool property_getter = false) {
    const std::string scope_kind =
        item.kind == "AstClassMethodDef"
            ? "class_method"
            : (property_getter
                   ? (item.kind == "AstClassPropDef" ? "class_property"
                                                     : "property")
                   : "function");
    const int scope_index =
        find_scope_index(scope_kind, item.span, string_value(item, "name"));
    const binder::Signature *signature = signature_for_scope(scope_index);
    auto node = make_node("HMethod", item.span);
    node->string_field("name", string_value(item, "name"));
    node->string_field("dispatch_side", dispatch_side);
    if (property_getter) {
      node->bool_field("property_getter", true);
    }
    // Carry the `native def`/`native class` binding through to the emitter so
    // it can record a code-object -> logical-symbol mapping for native dispatch
    // (native-packages 5c-ii). The Sputnik fallback body is lowered exactly as a
    // normal method; the binding only adds metadata.
    if (bool_value(item, "is_native") ||
        !string_value(item, "native_binding").empty()) {
      node->bool_field("is_native", bool_value(item, "is_native"));
      node->bool_field("native_only", bool_value(item, "native_only"));
      if (bool_value(item, "native_blocking"))
        node->bool_field("native_blocking", true);
      node->string_field("native_binding",
                         string_value(item, "native_binding"));
    }
    node->list_field("auto_assign", build_auto_assign_nodes(signature));
    std::unique_ptr<Node> signature_node =
        build_signature_node(signature, item.span);
    if (scope_index >= 0) {
      const ast::ListField *body = list_field(item, "body");
      std::vector<const ast::Expr *> body_items;
      if (body != nullptr) {
        for (const std::unique_ptr<ast::Expr> &stmt : body->values) {
          body_items.push_back(stmt.get());
        }
      }
      std::vector<CapturePlan> capture_plans;
      if (dispatch_side == "module") {
        capture_plans = build_module_method_capture_plans(scope_index);
      }
      const std::string procedure_id =
          lower_procedure(scope_index, string_value(item, "name"), "method",
                          procedure_name_for_owner(string_value(item, "name")),
                          signature, body_items, item.span, capture_plans,
                          nullptr, node_field(item, "signature"), &item);
      node->string_field("procedure", procedure_id);
      for (const Procedure &procedure : procedures_) {
        if (procedure.id == procedure_id && procedure.signature != nullptr) {
          signature_node = clone_node(*procedure.signature);
          break;
        }
      }
    }
    node->node_field("signature", std::move(signature_node));
    return node;
  }

  std::unique_ptr<Node>
  lower_clause_method_decl(const ast::Expr &item,
                           const std::string &dispatch_side) {
    const int scope_index =
        find_scope_index("function", item.span, string_value(item, "name"));
    const binder::Signature *signature = signature_for_scope(scope_index);
    auto node = make_node("HMethod", item.span);
    node->string_field("name", string_value(item, "name"));
    node->string_field("dispatch_side", dispatch_side);
    node->list_field("auto_assign", build_auto_assign_nodes(signature));
    std::unique_ptr<Node> signature_node =
        build_signature_node(signature, item.span);

    ProcedureContext context;
    ProcedureContext *saved = current_proc_;
    bool has_context = false;
    if (scope_index >= 0) {
      std::vector<CapturePlan> capture_plans;
      if (dispatch_side == "module") {
        capture_plans = build_module_method_capture_plans(scope_index);
      }

      Procedure procedure;
      procedure.id = "p" + std::to_string(procedures_.size());
      procedure.name = string_value(item, "name");
      procedure.kind = "method";
      procedure.owner = procedure_name_for_owner(string_value(item, "name"));
      procedure.span = item.span;
      procedure.signature = build_signature_node(signature, item.span);
      procedure.body = make_node("HSeq", item.span);
      procedures_.push_back(std::move(procedure));

      context.scope_index = scope_index;
      context.procedure_index = procedures_.size() - 1;
      context.has_object_receiver = scope_has_object_receiver(scope_index);
      initialize_locals(&context);
      initialize_captures(&context, capture_plans);
      current_proc_ = &context;
      lower_signature_defaults(
          procedures_[context.procedure_index].signature.get(),
          node_field(item, "base_signature"));
      signature_node =
          clone_node(*procedures_[context.procedure_index].signature);
      has_context = true;
      node->string_field("procedure", procedures_[context.procedure_index].id);
    }

    std::vector<std::unique_ptr<Node>> clauses;
    if (const ast::ListField *list = list_field(item, "clauses")) {
      for (const std::unique_ptr<ast::Expr> &clause : list->values) {
        clauses.push_back(lower_clause_node(*clause, signature));
      }
    }
    std::unique_ptr<Node> else_body =
        lower_body(list_field(item, "else_body"), item.span);
    if (has_context) {
      auto dispatch = make_node("HClauseDispatch", item.span);
      dispatch->list_field("clauses", clone_node_list(clauses));
      dispatch->node_field("else_body", clone_node(*else_body));

      std::vector<std::unique_ptr<Node>> body_items;
      auto last_set = make_node("HLastSet", item.span);
      last_set->node_field("expr", std::move(dispatch));
      body_items.push_back(std::move(last_set));
      procedures_[context.procedure_index].body->list_field(
          "items", std::move(body_items));
    }
    node->node_field("signature", std::move(signature_node));
    node->list_field("clauses", std::move(clauses));
    node->node_field("else_body", std::move(else_body));

    if (has_context) {
      current_proc_ = saved;
    }
    return node;
  }

  std::unique_ptr<Node> lower_clause_node(const ast::Expr &clause,
                                          const binder::Signature *signature) {
    auto node = make_node("HClause", clause.span);
    std::unique_ptr<Node> pattern_node = pattern::parse_pattern_text(
        string_value(clause, "pattern"), clause.span);
    std::unique_ptr<Node> compiled_pattern =
        pattern::compile_pattern_ir(*pattern_node);
    attach_pattern_matcher_exprs(compiled_pattern.get());
    node->string_field("subject_kind",
                       clause_subject_kind(*pattern_node, signature));
    node->node_field("pattern", std::move(pattern_node));
    node->node_field("compiled_pattern", std::move(compiled_pattern));
    if (const ast::Expr *guard = node_field(clause, "guard_expr")) {
      node->node_field("guard", lower_expr(*guard));
    }
    node->node_field("body",
                     lower_body(list_field(clause, "body"), clause.span));
    return node;
  }

  std::string clause_subject_kind(const ast::Expr &pattern,
                                  const binder::Signature *signature) const {
    if (pattern::is_map_subject_pattern(pattern)) {
      return "named_args_map";
    }
    if (pattern::is_tuple_subject_pattern(pattern)) {
      return "positional_tuple";
    }

    // RFC block-parameters §4.2: a block parameter does not participate in
    // clause dispatch, so it is excluded from the positional-subject count.
    if (signature != nullptr) {
      std::size_t positional_count = 0;
      for (const binder::ParamDescriptor &param : signature->params) {
        if (param.kind == "positional") {
          ++positional_count;
        }
      }
      if (positional_count == 1) {
        return "single_positional";
      }
    }
    return "positional_tuple";
  }

  std::unique_ptr<Node> build_signature_node(const binder::Signature *signature,
                                             const lexer::Span &fallback_span) {
    auto node = make_node("HSignature", fallback_span);
    std::vector<std::unique_ptr<Node>> params;
    if (signature != nullptr) {
      node->span = signature->span;
      if (!signature->return_type_expr.empty()) {
        node->string_field("return_type_expr", signature->return_type_expr);
      }
      if (signature->has_effect_row) {
        node->bool_field("has_effect_row", true);
        node->string_field("effect_row_expr", signature->effect_row_expr);
      }
      for (const binder::ParamDescriptor &param : signature->params) {
        auto param_node = make_node("HParam", param.span);
        param_node->string_field("external_name", param.external_name);
        param_node->string_field("local_name", param.local_name);
        param_node->string_field("kind", param.kind);
        param_node->string_field("auto_assign_kind", param.auto_assign_kind);
        param_node->string_field("auto_assign_target",
                                 param.auto_assign_target);
        param_node->string_field("type_expr", param.type_expr);
        param_node->bool_field("has_default", param.has_default);
        param_node->string_field("default_kind", param.default_kind);
        if (param.source_named_callable) {
          param_node->bool_field("source_named_callable", true);
          param_node->bool_field("nullable_named_callable",
                                 param.nullable_named_callable);
        }
        params.push_back(std::move(param_node));
      }
    }
    node->list_field("params", std::move(params));
    return node;
  }

  void attach_pattern_matcher_exprs(ast::Expr *compiled_pattern) {
    if (compiled_pattern == nullptr) {
      return;
    }
    attach_pattern_matcher_exprs_impl(compiled_pattern);
  }

  void attach_pattern_matcher_exprs_impl(ast::Expr *node) {
    if (node == nullptr) {
      return;
    }
    if (node->kind == "PIrMatcherExpr" || node->kind == "PMatcherExpr" ||
        node->kind == "PIrMembership" || node->kind == "PMembership") {
      attach_matcher_expr(node, "expr_text");
    } else if (node->kind == "PIrDynamic" || node->kind == "PDynamic") {
      attach_matcher_expr(node, "matcher_text");
    }
    for (ast::NodeField &field : node->node_fields) {
      attach_pattern_matcher_exprs_impl(field.value.get());
    }
    for (ast::ListField &field : node->list_fields) {
      for (std::unique_ptr<ast::Expr> &value : field.values) {
        attach_pattern_matcher_exprs_impl(value.get());
      }
    }
  }

  void attach_matcher_expr(ast::Expr *node, const std::string &field_name) {
    if (node == nullptr) {
      return;
    }
    std::unique_ptr<Node> parsed_expr = pattern::parse_matcher_expression(
        string_value(*node, field_name), node->span);
    if (parsed_expr == nullptr) {
      return;
    }
    node->node_field("matcher_expr", lower_expr(*parsed_expr));
  }

  void lower_signature_defaults(ast::Expr *signature_node,
                                const ast::Expr *ast_signature) {
    if (signature_node == nullptr || ast_signature == nullptr) {
      return;
    }
    ast::ListField *hir_params = mutable_list_field(*signature_node, "params");
    const ast::ListField *ast_params = list_field(*ast_signature, "params");
    if (hir_params == nullptr || ast_params == nullptr) {
      return;
    }
    const std::size_t count =
        std::min(hir_params->values.size(), ast_params->values.size());
    for (std::size_t i = 0; i < count; ++i) {
      ast::Expr *hir_param = hir_params->values[i].get();
      if (hir_param == nullptr) {
        continue;
      }
      const ast::Expr *ast_param = ast_params->values[i].get();
      const ast::Expr *default_expr =
          ast_param == nullptr ? nullptr
                               : node_field(*ast_param, "default_expr");
      if (default_expr != nullptr) {
        hir_param->node_field("default_expr", lower_expr(*default_expr));
      }
    }
  }

  std::vector<std::unique_ptr<Node>>
  build_auto_assign_nodes(const binder::Signature *signature) {
    std::vector<std::unique_ptr<Node>> nodes;
    if (signature == nullptr) {
      return nodes;
    }
    for (const binder::ParamDescriptor &param : signature->params) {
      if (!signature_param_has_auto_assign(param)) {
        continue;
      }
      auto node = make_node("HAutoAssign", param.span);
      node->string_field("local_name", param.local_name);
      node->string_field("target", param.auto_assign_target);
      node->string_field("target_kind",
                         param.auto_assign_kind == "@" ? "ivar" : "cvar");
      nodes.push_back(std::move(node));
    }
    return nodes;
  }

  std::string
  lower_module_procedure(int scope_index,
                         const std::vector<const ast::Expr *> &body_items,
                         const std::string &kind = "module_init") {
    return lower_procedure(scope_index, "__module_init__", kind,
                           "__module_init__", nullptr, body_items,
                           module_span());
  }

  std::string lower_procedure(
      int scope_index, const std::string &name, const std::string &kind,
      const std::string &owner, const binder::Signature *signature,
      const std::vector<const ast::Expr *> &body_items, const lexer::Span &span,
      const std::vector<CapturePlan> &capture_plans = {},
      const ast::Expr *signature_override = nullptr,
      const ast::Expr *ast_signature = nullptr,
      const ast::Expr *handler_owner = nullptr,
      bool nonlocal_return_block = false,
      const ast::Expr *block_owner = nullptr) {
    Procedure procedure;
    procedure.id = "p" + std::to_string(procedures_.size());
    procedure.name = name;
    procedure.kind = kind;
    procedure.owner = owner;
    procedure.nonlocal_return_block = nonlocal_return_block;
    procedure.span = span;
    procedure.signature = signature_override != nullptr
                              ? clone_node(*signature_override)
                              : build_signature_node(signature, span);
    procedure.body = make_node("HSeq", span);
    procedures_.push_back(std::move(procedure));

    const std::size_t procedure_index = procedures_.size() - 1;
    ProcedureContext context;
    context.scope_index = scope_index;
    context.procedure_index = procedure_index;
    context.has_object_receiver = scope_has_object_receiver(scope_index);
    initialize_locals(&context);
    initialize_captures(&context, capture_plans);

    ProcedureContext *saved = current_proc_;
    current_proc_ = &context;
    if (block_owner != nullptr) {
      // Container expressions in parameter patterns run inside this closure
      // and must load its captures rather than the enclosing local registers.
      auto patterns = build_block_param_patterns(*block_owner);
      procedures_[procedure_index].param_patterns = std::move(patterns);
    }
    lower_signature_defaults(procedures_[procedure_index].signature.get(),
                             ast_signature);
    std::vector<std::unique_ptr<Node>> statements;
    if (handler_owner != nullptr &&
        (has_non_empty_list_field(*handler_owner, "rescues") ||
         bool_value(*handler_owner, "has_ensure"))) {
      auto last_set = make_node("HLastSet", handler_owner->span);
      last_set->node_field("expr", lower_try_like(*handler_owner));
      statements.push_back(std::move(last_set));
    } else {
      for (const ast::Expr *item : body_items) {
        statements.push_back(lower_stmt(*item));
      }
    }
    procedures_[procedure_index].body->list_field("items",
                                                  std::move(statements));
    current_proc_ = saved;

    return procedures_[procedure_index].id;
  }

  void initialize_locals(ProcedureContext *context) {
    if (context->scope_index < 0) {
      return;
    }
    std::vector<const binder::Binding *> bindings;
    collect_local_bindings_for_procedure(context->scope_index,
                                         context->scope_index, &bindings);
    std::sort(bindings.begin(), bindings.end(), binding_less);
    auto add_binding_slot = [&](const binder::Binding *binding_ptr,
                                const std::string &role_override = "") {
      if (binding_ptr == nullptr || !binding_has_slot(*binding_ptr) ||
          context->slot_by_binding_id.count(binding_ptr->id) != 0U) {
        return false;
      }
      const std::string slot = "l" + std::to_string(context->next_slot++);
      context->slot_by_binding_id.emplace(binding_ptr->id, slot);
      procedures_[context->procedure_index].locals.push_back(ProcedureLocal{
          slot, binding_ptr->name,
          role_override.empty() ? binding_ptr->role : role_override,
          binding_ptr->kind, binding_ptr->span});
      return true;
    };

    const ast::ListField *signature_params =
        list_field(*procedures_[context->procedure_index].signature, "params");
    if (signature_params != nullptr) {
      for (const std::unique_ptr<ast::Expr> &param : signature_params->values) {
        const std::string local_name = string_value(*param, "local_name");
        if (local_name.empty()) {
          continue;
        }
        const binder::Binding *param_binding = nullptr;
        for (const binder::Binding *binding_ptr : bindings) {
          if (binding_ptr != nullptr && binding_ptr->name == local_name &&
              (binding_ptr->role == "param" ||
               binding_ptr->role == "block_param" ||
               binding_ptr->role == "implicit_block_param")) {
            param_binding = binding_ptr;
            break;
          }
        }
        const std::string role_override =
            param_binding != nullptr && param_binding->role == "block_param"
                ? "param"
                : "";
        if (add_binding_slot(param_binding, role_override)) {
          continue;
        }
        const std::string slot = "l" + std::to_string(context->next_slot++);
        procedures_[context->procedure_index].locals.push_back(ProcedureLocal{
            slot, local_name, "param", "synthetic", param->span});
      }
    }
    for (const binder::Binding *binding_ptr : bindings) {
      add_binding_slot(binding_ptr);
    }
  }

  void collect_local_bindings_for_procedure(
      int root_scope_index, int scope_index,
      std::vector<const binder::Binding *> *bindings) const {
    if (scope_index < 0) {
      return;
    }
    const binder::Scope &scope = graph_.scopes[scope_index];
    for (const std::string &binding_id : scope.bindings) {
      const binder::Binding *binding = binding_for_id(binding_id);
      if (binding != nullptr) {
        bindings->push_back(binding);
      }
    }

    const auto children_found = block_children_by_scope_.find(scope_index);
    if (children_found == block_children_by_scope_.end()) {
      return;
    }
    for (int child_scope_index : children_found->second) {
      if (child_scope_index < 0) {
        continue;
      }
      const binder::Scope &child_scope = graph_.scopes[child_scope_index];
      if (child_scope_index != root_scope_index &&
          child_scope.owner == "block_suffix") {
        continue;
      }
      collect_local_bindings_for_procedure(root_scope_index, child_scope_index,
                                           bindings);
    }
  }

  void initialize_captures(ProcedureContext *context,
                           const std::vector<CapturePlan> &capture_plans) {
    for (const CapturePlan &capture : capture_plans) {
      if (capture.binding == nullptr) {
        continue;
      }
      context->capture_slot_by_binding_id.emplace(capture.binding->id,
                                                  capture.slot);
      procedures_[context->procedure_index].captures.push_back(ProcedureCapture{
          capture.slot, capture.binding->name, capture.source_kind,
          capture.source_slot, capture.binding->name, capture.binding->span});
    }
  }

  std::string allocate_temp_local(const lexer::Span &span) {
    if (current_proc_ == nullptr) {
      return "";
    }
    const std::string slot = "l" + std::to_string(current_proc_->next_slot++);
    const std::string name =
        "__tmp" + std::to_string(current_proc_->next_temp_id++);
    procedures_[current_proc_->procedure_index].locals.push_back(
        ProcedureLocal{slot, name, "temp", "synthetic", span});
    return slot;
  }

  std::unique_ptr<Node> make_load_local(const std::string &slot,
                                        const lexer::Span &span) {
    auto node = make_node("HLoadLocal", span);
    node->string_field("slot", slot);
    return node;
  }

  std::unique_ptr<Node> make_null_const(const lexer::Span &span) {
    auto node = make_node("HConst", span);
    node->string_field("token", "KEYWORD_NULL");
    node->string_field("value", "null");
    return node;
  }

  std::unique_ptr<Node> make_bool_const(bool value, const lexer::Span &span) {
    auto node = make_node("HConst", span);
    node->string_field("token", value ? "KEYWORD_TRUE" : "KEYWORD_FALSE");
    node->string_field("value", value ? "true" : "false");
    return node;
  }

  std::unique_ptr<Node> make_const_str(const std::string &value,
                                       const lexer::Span &span) {
    auto node = make_node("HConstStr", span);
    node->string_field("value", value);
    return node;
  }

  std::unique_ptr<Node> make_expr_body(std::unique_ptr<Node> expr) {
    auto body = make_node("HSeq", expr->span);
    std::vector<std::unique_ptr<Node>> items;
    auto stmt = make_node("HLastSet", expr->span);
    stmt->node_field("expr", std::move(expr));
    items.push_back(std::move(stmt));
    body->list_field("items", std::move(items));
    return body;
  }

  std::unique_ptr<Node> lower_condition(const ast::Expr &expr) {
    // Publish the completed source condition before entering either branch.
    // Logical operands and compiler-generated guards do not publish their
    // intermediate values: `and`/`or` retain the incoming $_ while evaluating.
    auto node = make_node("HLastSet", expr.span);
    node->node_field("expr", lower_expr(expr));
    return node;
  }

  std::unique_ptr<Node> wrap_safe_guard(std::unique_ptr<Node> current,
                                        const std::string &temp_slot,
                                        std::unique_ptr<Node> else_expr,
                                        const lexer::Span &span) {
    auto store = make_node("HStoreLocal", current->span);
    store->string_field("slot", temp_slot);
    store->node_field("expr", std::move(current));

    auto cond = make_node("HIsNull", store->span);
    cond->node_field("expr", std::move(store));

    auto node = make_node("HIf", span);
    node->node_field("cond", std::move(cond));
    node->node_field("then_body", make_expr_body(make_null_const(span)));
    node->node_field("else_body", make_expr_body(std::move(else_expr)));
    return node;
  }

  std::unique_ptr<Node> lower_rescue_clause(const ast::Expr &clause) {
    auto node = make_node("HRescue", clause.span);
    node->string_field("binding", string_value(clause, "binding"));
    std::vector<std::unique_ptr<Node>> matchers;
    if (const ast::ListField *list = list_field(clause, "matchers")) {
      for (const std::unique_ptr<ast::Expr> &matcher : list->values) {
        auto lowered = make_node("HRescueMatcher", matcher->span);
        lowered->string_field("type_expr", string_value(*matcher, "type_expr"));
        matchers.push_back(std::move(lowered));
      }
    }
    node->list_field("matchers", std::move(matchers));
    node->node_field("body",
                     lower_body(list_field(clause, "body"), clause.span));
    return node;
  }

  std::unique_ptr<Node> lower_try_like(const ast::Expr &expr) {
    auto node = make_node("HTry", expr.span);
    node->node_field("body", lower_body(list_field(expr, "body"), expr.span));
    std::vector<std::unique_ptr<Node>> rescues;
    if (const ast::ListField *list = list_field(expr, "rescues")) {
      for (const std::unique_ptr<ast::Expr> &rescue : list->values) {
        rescues.push_back(lower_rescue_clause(*rescue));
      }
    }
    node->list_field("rescues", std::move(rescues));
    if (bool_value(expr, "has_ensure")) {
      node->bool_field("has_ensure", true);
      node->node_field("ensure_body",
                       lower_body(list_field(expr, "ensure_body"), expr.span));
    }
    return node;
  }

  std::unique_ptr<Node> lower_stmt(const ast::Expr &item) {
    if (item.kind == "AstExprStmt") {
      if (bool_value(item, "preserve_last")) {
        if (const auto *expr = node_field(item, "expr")) {
          auto lowered = lower_expr(*expr);
          lowered->bool_field("preserve_last", true);
          return lowered;
        }
      }
      auto node = make_node("HLastSet", item.span);
      if (const ast::Expr *expr = node_field(item, "expr")) {
        node->node_field("expr", lower_expr(*expr));
      }
      return node;
    }
    if (item.kind == "AstClassDef" || item.kind == "AstMixinDef" ||
        item.kind == "AstDefStmt" || item.kind == "AstClassMethodDef" ||
        item.kind == "AstClauseDef" || item.kind == "AstIncludeStmt" ||
        item.kind == "AstExtendStmt") {
      return lower_item_decl(item, "module");
    }
    if (ast_is_property_decl(item)) {
      auto node = make_node("HUnsupported", item.span);
      node->string_field("source_kind", item.kind);
      return node;
    }
    auto node = make_node("HLastSet", item.span);
    node->node_field("expr", lower_expr(item));
    return node;
  }

  std::unique_ptr<Node> lower_expr(const ast::Expr &expr) {
    if (expr.kind == "AstQualifiedRef") {
      auto value = make_node("HLoadConst", expr.span);
      const auto module = string_value(expr, "module");
      value->string_field("path", module.empty() ? string_value(expr, "name")
                                                : module + "." + string_value(expr, "name"));
      return value;
    }
    if (expr.kind == "AstThen") {
      const auto *parts = list_field(expr, "items");
      // HLet evaluates scaffolding without publishing source-statement $_.
      if (bool_value(expr, "preserve_last")) {
        if (parts->values.empty()) return make_null_const(expr.span);
        auto result = lower_expr(*parts->values.back());
        for (std::size_t i = parts->values.size() - 1; i > 0; --i) {
          auto let = make_node("HLet", parts->values[i - 1]->span);
          let->node_field("binding", lower_expr(*parts->values[i - 1]));
          let->node_field("body", std::move(result));
          result = std::move(let);
        }
        return result;
      }
      auto seq = make_node("HSeq", expr.span);
      std::vector<std::unique_ptr<Node>> items;
      for (const auto &item : parts->values) {
        auto set = make_node("HLastSet", item->span);
        set->node_field("expr", lower_expr(*item));
        items.push_back(std::move(set));
      }
      seq->list_field("items", std::move(items));
      return seq;
    }
    if (expr.kind == "AstStringLiteral") {
      std::vector<std::unique_ptr<Node>> parts;
      std::string static_value;
      bool can_collapse_static = !bool_value(expr, "interpolation");
      if (const ast::ListField *list = list_field(expr, "parts")) {
        for (const std::unique_ptr<ast::Expr> &part : list->values) {
          if (part->kind == "AstStringText" ||
              part->kind == "AstStringEscape") {
            const std::string value = string_value(*part, "value");
            if (can_collapse_static) {
              static_value += value;
            } else {
              parts.push_back(make_const_str(value, part->span));
            }
          } else if (part->kind == "AstStringExpr") {
            can_collapse_static = false;
            if (const ast::Expr *inner = node_field(*part, "expr")) {
              auto stringify = make_node("HStringify", inner->span);
              stringify->string_field("mode", "display");
              stringify->node_field("expr", lower_expr(*inner));
              parts.push_back(std::move(stringify));
            }
          }
        }
      }
      if (can_collapse_static) {
        return make_const_str(static_value, expr.span);
      }
      auto node = make_node("HStringBuild", expr.span);
      node->list_field("parts", std::move(parts));
      return node;
    }
    if (expr.kind == "AstInterpolatedString") {
      auto node = make_node("HStringBuild", expr.span);
      std::vector<std::unique_ptr<Node>> parts;
      if (const ast::ListField *list = list_field(expr, "parts")) {
        for (const std::unique_ptr<ast::Expr> &part : list->values) {
          if (part->kind == "AstInterpolationLiteral") {
            parts.push_back(make_const_str(
                unquote_string_literal(string_value(*part, "value")),
                part->span));
          } else if (part->kind == "AstInterpolationExpr") {
            if (const ast::Expr *inner = node_field(*part, "expr")) {
              auto stringify = make_node("HStringify", inner->span);
              stringify->string_field("mode", "display");
              stringify->node_field("expr", lower_expr(*inner));
              parts.push_back(std::move(stringify));
            }
          }
        }
      }
      node->list_field("parts", std::move(parts));
      return node;
    }
    if (expr.kind == "AstLiteral") {
      auto node = make_node("HConst", expr.span);
      node->string_field("token", string_value(expr, "token"));
      node->string_field("value", string_value(expr, "value"));
      return node;
    }
    if (expr.kind == "AstGroup") {
      return lower_expr(*node_field_required(expr, "expr"));
    }
    if (expr.kind == "AstListLiteral" || expr.kind == "AstTupleLiteral" ||
        expr.kind == "AstSetLiteral") {
      const char *kind = expr.kind == "AstListLiteral"
                             ? "HListLiteral"
                             : (expr.kind == "AstTupleLiteral" ? "HTupleLiteral"
                                                               : "HSetLiteral");
      auto node = make_node(kind, expr.span);
      std::vector<std::unique_ptr<Node>> elements;
      if (const ast::ListField *list = list_field(expr, "elements")) {
        for (const std::unique_ptr<ast::Expr> &element : list->values) {
          if (element->kind == "AstArrayElement" ||
              element->kind == "AstSetElement") {
            auto lowered = make_node("HConditionalElement", element->span);
            if (const ast::Expr *condition =
                    node_field(*element, "condition")) {
              lowered->string_field("condition_kind",
                                    string_value(*condition, "kind"));
              if (const ast::Expr *condition_expr =
                      node_field(*condition, "expr")) {
                lowered->node_field("condition",
                                    lower_condition(*condition_expr));
              }
            }
            if (const ast::Expr *value = node_field(*element, "expr")) {
              lowered->node_field("value", lower_expr(*value));
            }
            elements.push_back(std::move(lowered));
          } else if (element->kind == "AstArraySpread" ||
                     element->kind == "AstSetSpread") {
            auto lowered = make_node("HSpreadElement", element->span);
            if (const ast::Expr *value = node_field(*element, "expr")) {
              lowered->node_field("expr", lower_expr(*value));
            }
            if (const ast::Expr *condition =
                    node_field(*element, "condition")) {
              lowered->string_field("condition_kind",
                                    string_value(*condition, "kind"));
              if (const ast::Expr *condition_expr =
                      node_field(*condition, "expr")) {
                lowered->node_field("condition",
                                    lower_condition(*condition_expr));
              }
            }
            elements.push_back(std::move(lowered));
          } else {
            elements.push_back(lower_expr(*element));
          }
        }
      }
      node->list_field("elements", std::move(elements));
      return node;
    }
    if (expr.kind == "AstMapLiteral") {
      auto node = make_node("HMapLiteral", expr.span);
      // Carry the literal's container kind (Map/HashMap vs StrictMap/
      // StrictHashMap) so the emitter can mark strict (exact-key) construction.
      if (const std::string collection_type =
              string_value(expr, "collection_type");
          !collection_type.empty()) {
        node->string_field("collection_type", collection_type);
      }
      std::vector<std::unique_ptr<Node>> entries;
      if (const ast::ListField *list = list_field(expr, "entries")) {
        for (const std::unique_ptr<ast::Expr> &entry : list->values) {
          if (entry->kind == "AstMapSpread") {
            auto lowered = make_node("HMapSpread", entry->span);
            if (const ast::Expr *value = node_field(*entry, "expr")) {
              lowered->node_field("expr", lower_expr(*value));
            }
            if (const ast::Expr *condition = node_field(*entry, "condition")) {
              lowered->string_field("condition_kind",
                                    string_value(*condition, "kind"));
              if (const ast::Expr *condition_expr =
                      node_field(*condition, "expr")) {
                lowered->node_field("condition",
                                    lower_condition(*condition_expr));
              }
            }
            entries.push_back(std::move(lowered));
            continue;
          }
          auto lowered = make_node("HMapEntry", entry->span);
          lowered->string_field("key_kind", string_value(*entry, "key_kind"));
          lowered->string_field("key", string_value(*entry, "key"));
          if (const ast::Expr *key_expr = node_field(*entry, "key_expr")) {
            lowered->node_field("key_expr", lower_expr(*key_expr));
          }
          if (const ast::Expr *value = node_field(*entry, "value")) {
            lowered->node_field("value", lower_expr(*value));
          }
          if (const ast::Expr *condition = node_field(*entry, "condition")) {
            lowered->string_field("condition_kind",
                                  string_value(*condition, "kind"));
            if (const ast::Expr *condition_expr =
                    node_field(*condition, "expr")) {
              lowered->node_field("condition",
                                  lower_condition(*condition_expr));
            }
          }
          entries.push_back(std::move(lowered));
        }
      }
      node->list_field("entries", std::move(entries));
      return node;
    }
    if (expr.kind == "AstName") {
      auto value = lower_name(expr, "name");
      // Member/property reads already perform their one implicit invocation.
      // A lexical read may dynamically hold a function, so preserve the raw
      // load under a bare CALL. Explicit call and & contexts bypass this arm.
      if (value->kind == "HLoadLocal" || value->kind == "HLoadCapture" ||
          value->kind == "HLoadConst" || value->kind == "HLoadName" ||
          value->kind == "HLoadNotebookSlot") {
        auto call = make_node("HCall", expr.span);
        call->bool_field("bare_identifier", true);
        call->string_field("binding_name", string_value(expr, "name"));
        call->node_field("callable", std::move(value));
        call->list_field("pos_args", {});
        call->list_field("kw_args", {});
        return call;
      }
      return value;
    }
    if (expr.kind == "AstPlaceholder") {
      return lower_name(expr, "placeholder");
    }
    if (expr.kind == "AstLastValue") {
      return make_node("HLastGet", expr.span);
    }
    if (expr.kind == "AstIvar") {
      auto node = make_node("HLoadIvar", expr.span);
      node->string_field("name", string_value(expr, "name"));
      return node;
    }
    if (expr.kind == "AstCvar") {
      auto node = make_node("HLoadCvar", expr.span);
      node->string_field("name", string_value(expr, "name"));
      return node;
    }
    if (expr.kind == "AstUnary") {
      auto node = make_node("HSend", expr.span);
      node->node_field("receiver",
                       lower_expr(*node_field_required(expr, "operand")));
      node->string_field("selector",
                         map_unary_selector(string_value(expr, "op")));
      node->list_field("pos_args", {});
      node->list_field("kw_args", {});
      return node;
    }
    if (expr.kind == "AstCompareChain") {
      auto node = make_node("HCompareChain", expr.span);
      node->node_field("first",
                       lower_expr(*node_field_required(expr, "first")));
      std::vector<std::unique_ptr<Node>> links;
      if (const ast::ListField *list = list_field(expr, "links")) {
        for (const std::unique_ptr<ast::Expr> &link : list->values) {
          auto lowered = make_node("HCompareLink", link->span);
          lowered->string_field("op", string_value(*link, "op"));
          lowered->node_field("right",
                              lower_expr(*node_field_required(*link, "right")));
          links.push_back(std::move(lowered));
        }
      }
      node->list_field("links", std::move(links));
      return node;
    }
    if (expr.kind == "AstBinary") {
      const std::string op = string_value(expr, "op");
      if (op == "and" || op == "or" || op == "??") {
        auto node = make_node("HLogical", expr.span);
        node->string_field("op", op);
        node->node_field("left",
                         lower_expr(*node_field_required(expr, "left")));
        node->node_field("right",
                         lower_expr(*node_field_required(expr, "right")));
        return node;
      }
      if (op == "in") {
        auto node = make_node("HSend", expr.span);
        node->node_field("receiver",
                         lower_expr(*node_field_required(expr, "right")));
        node->string_field("selector", "contains?");
        std::vector<std::unique_ptr<Node>> pos_args;
        pos_args.push_back(lower_expr(*node_field_required(expr, "left")));
        node->list_field("pos_args", std::move(pos_args));
        node->list_field("kw_args", {});
        return node;
      }
      if (op == ".." || op == "...") {
        auto node = make_node("HSend", expr.span);
        auto receiver = make_node("HLoadConst", expr.span);
        receiver->string_field("path", "Range");
        node->node_field("receiver", std::move(receiver));
        node->string_field("selector", "new");
        std::vector<std::unique_ptr<Node>> pos_args;
        pos_args.push_back(lower_expr(*node_field_required(expr, "left")));
        pos_args.push_back(lower_expr(*node_field_required(expr, "right")));
        node->list_field("pos_args", std::move(pos_args));
        std::vector<std::unique_ptr<Node>> kw_args;
        auto inclusive = make_node("HKeywordArg", expr.span);
        inclusive->string_field("name", "inclusive_end");
        inclusive->node_field("value", make_bool_const(op == "..", expr.span));
        kw_args.push_back(std::move(inclusive));
        if (const ast::Expr *step = node_field(expr, "step")) {
          auto step_arg = make_node("HKeywordArg", step->span);
          step_arg->string_field("name", "step");
          step_arg->node_field("value", lower_expr(*step));
          kw_args.push_back(std::move(step_arg));
        }
        node->list_field("kw_args", std::move(kw_args));
        return node;
      }
      auto node = make_node("HSend", expr.span);
      node->node_field("receiver",
                       lower_expr(*node_field_required(expr, "left")));
      node->string_field("selector", op);
      std::vector<std::unique_ptr<Node>> pos_args;
      pos_args.push_back(lower_expr(*node_field_required(expr, "right")));
      node->list_field("pos_args", std::move(pos_args));
      node->list_field("kw_args", {});
      return node;
    }
    if (expr.kind == "AstAssign") {
      return lower_assign(expr);
    }
    if (expr.kind == "AstPatternAssign") {
      return lower_pattern_assign(expr);
    }
    if (expr.kind == "AstRaise") {
      auto node = make_node("HRaise", expr.span);
      if (const ast::Expr *value = node_field(expr, "expr")) {
        node->node_field("expr", lower_expr(*value));
      }
      return node;
    }
    if (expr.kind == "AstThrow") {
      auto node = make_node("HThrow", expr.span);
      if (const ast::Expr *tag = node_field(expr, "tag")) {
        node->node_field("tag", lower_expr(*tag));
      }
      if (const ast::Expr *value = node_field(expr, "value")) {
        node->node_field("value", lower_expr(*value));
      }
      return node;
    }
    if (expr.kind == "AstCatch") {
      auto node = make_node("HCatch", expr.span);
      node->node_field("tag", lower_expr(*node_field_required(expr, "tag")));
      node->node_field("body", lower_body(list_field(expr, "body"), expr.span));
      return node;
    }
    if (expr.kind == "AstTry") {
      return lower_try_like(expr);
    }
    if (expr.kind == "AstInlineIfExpr") {
      auto node = make_node("HIf", expr.span);
      node->node_field("cond",
                       lower_condition(*node_field_required(expr, "condition")));

      std::vector<std::unique_ptr<Node>> then_items;
      auto then_last = make_node("HLastSet", expr.span);
      then_last->node_field(
          "expr", lower_expr(*node_field_required(expr, "consequent")));
      then_items.push_back(std::move(then_last));
      auto then_body = make_node("HSeq", expr.span);
      then_body->list_field("items", std::move(then_items));

      std::vector<std::unique_ptr<Node>> else_items;
      auto else_last = make_node("HLastSet", expr.span);
      else_last->node_field(
          "expr", lower_expr(*node_field_required(expr, "alternative")));
      else_items.push_back(std::move(else_last));
      auto else_body = make_node("HSeq", expr.span);
      else_body->list_field("items", std::move(else_items));

      node->node_field("then_body", std::move(then_body));
      node->node_field("else_body", std::move(else_body));
      return node;
    }
    if (expr.kind == "AstIf") {
      auto node = make_node("HIf", expr.span);
      node->node_field("cond",
                       lower_condition(*node_field_required(expr, "cond")));
      node->node_field("then_body",
                       lower_body(list_field(expr, "then_body"), expr.span));
      node->node_field("else_body",
                       lower_body(list_field(expr, "else_body"), expr.span));
      return node;
    }
    if (expr.kind == "AstUnless") {
      auto node = make_node("HIf", expr.span);
      auto negated = make_node("HSend", expr.span);
      negated->node_field("receiver",
                          lower_condition(*node_field_required(expr, "cond")));
      negated->string_field("selector", "not");
      negated->list_field("pos_args", {});
      negated->list_field("kw_args", {});
      node->node_field("cond", std::move(negated));
      node->node_field("then_body",
                       lower_body(list_field(expr, "then_body"), expr.span));
      node->node_field("else_body",
                       lower_body(list_field(expr, "else_body"), expr.span));
      return node;
    }
    if (expr.kind == "AstWhile" || expr.kind == "AstUntil" ||
        expr.kind == "AstDoWhile" || expr.kind == "AstLoop") {
      auto node = make_node("HLoop", expr.span);
      node->string_field("kind", map_loop_kind(expr.kind));
      if (const ast::Expr *cond = node_field(expr, "cond")) {
        node->node_field("cond", lower_condition(*cond));
      }
      node->node_field("body", lower_body(list_field(expr, "body"), expr.span));
      return node;
    }
    if (expr.kind == "AstBreak") {
      auto node = make_node("HBreak", expr.span);
      if (const ast::Expr *value = node_field(expr, "value")) {
        node->node_field("value", lower_expr(*value));
      }
      return node;
    }
    if (expr.kind == "AstNext") {
      auto node = make_node("HNext", expr.span);
      if (const ast::Expr *value = node_field(expr, "value")) {
        node->node_field("value", lower_expr(*value));
      } else {
        // Bare `next` finishes the iteration with the current `$_`, mirroring
        // the implicit body-result rule (and bare `return`).
        node->node_field("value", make_node("HLastGet", expr.span));
      }
      return node;
    }
    if (expr.kind == "AstReturn") {
      const bool nonlocal =
          current_proc_ != nullptr &&
          procedures_[current_proc_->procedure_index].nonlocal_return_block;
      auto node =
          make_node(nonlocal ? "HNonlocalReturn" : "HReturn", expr.span);
      if (const ast::Expr *value = node_field(expr, "value")) {
        node->node_field("value", lower_expr(*value));
      } else {
        // Bare `return` completes the callable with the current `$_`,
        // matching the implicit body-result rule.
        node->node_field("value", make_node("HLastGet", expr.span));
      }
      return node;
    }
    if (expr.kind == "AstCase") {
      auto node = make_node("HMatchDispatch", expr.span);
      node->node_field("scrutinee",
                       lower_expr(*node_field_required(expr, "scrutinee")));
      std::vector<std::unique_ptr<Node>> arms;
      if (const ast::ListField *list = list_field(expr, "arms")) {
        for (const std::unique_ptr<ast::Expr> &arm : list->values) {
          arms.push_back(lower_expr(*arm));
        }
      }
      node->list_field("arms", std::move(arms));
      node->node_field("else_body",
                       lower_body(list_field(expr, "else_body"), expr.span));
      node->string_field("fail_mode",
                         bool_value(expr, "strict") ? "match_error" : "null");
      return node;
    }
    if (expr.kind == "AstCaseArm") {
      auto node = make_node("HMatchArm", expr.span);
      std::unique_ptr<Node> pattern_node =
          pattern::parse_pattern_text(string_value(expr, "pattern"), expr.span);
      std::unique_ptr<Node> compiled_pattern =
          pattern::compile_pattern_ir(*pattern_node);
      attach_pattern_matcher_exprs(compiled_pattern.get());
      node->node_field("pattern", std::move(pattern_node));
      node->node_field("compiled_pattern", std::move(compiled_pattern));
      if (const ast::Expr *guard = node_field(expr, "guard_expr")) {
        node->node_field("guard", lower_condition(*guard));
      }
      node->node_field("body", lower_body(list_field(expr, "body"), expr.span));
      return node;
    }
    if (expr.kind == "AstPostfixChain") {
      return lower_postfix_chain(expr);
    }
    if (expr.kind == "AstBlock") {
      return lower_block(expr);
    }
    if (expr.kind == "AstCallableRef") {
      const std::string ref_kind = string_value(expr, "ref_kind");
      const ast::Expr *value =
          node_field(expr, ref_kind == "binding" ? "target" : "closure");
      if (value != nullptr) {
        if (ref_kind == "binding" && value->kind == "AstName")
          return lower_name(*value, "name");
        const auto *receiver = node_field(expr, "receiver");
        if (ref_kind == "class_side" && receiver &&
            receiver->kind == "AstName" && !notebook_options_) {
          auto node = make_node("HSend", expr.span);
          node->bool_field("callable_reference", true);
          node->node_field("receiver", lower_expr(*receiver));
          node->string_field("selector", string_value(expr, "selector"));
          std::vector<std::unique_ptr<Node>> fallback;
          fallback.push_back(lower_expr(*value));
          node->list_field("pos_args", std::move(fallback));
          node->list_field("kw_args", {});
          return node;
        }
        return lower_expr(*value);
      }
      auto node = make_node("HUnsupported", expr.span);
      node->string_field("source_kind", "AstCallableRef");
      return node;
    }
    if (expr.kind == "AstKeywordArg") {
      auto node = make_node("HKeywordArg", expr.span);
      node->string_field("name", string_value(expr, "name"));
      if (const ast::Expr *value = node_field(expr, "value")) {
        node->node_field("value", lower_expr(*value));
      }
      return node;
    }
    if (expr.kind == "AstSpreadArg") {
      auto node = make_node("HCallArgSpread", expr.span);
      if (const ast::Expr *value = node_field(expr, "expr")) {
        node->node_field("expr", lower_expr(*value));
      }
      return node;
    }
    if (expr.kind == "AstKeywordSpreadArg") {
      auto node = make_node("HCallKwargSpread", expr.span);
      if (const ast::Expr *value = node_field(expr, "expr")) {
        node->node_field("expr", lower_expr(*value));
      }
      return node;
    }
    auto node = make_node("HUnsupported", expr.span);
    node->string_field("source_kind", expr.kind);
    return node;
  }

  const ast::Expr *node_field_required(const ast::Expr &expr,
                                       const std::string &name) const {
    const ast::Expr *value = node_field(expr, name);
    if (value != nullptr) {
      return value;
    }
    return &expr;
  }

  std::unique_ptr<Node> lower_body(const ast::ListField *items,
                                   const lexer::Span &fallback_span) {
    auto node = make_node("HSeq", fallback_span);
    std::vector<std::unique_ptr<Node>> values;
    if (items != nullptr) {
      for (const std::unique_ptr<ast::Expr> &item : items->values) {
        values.push_back(lower_stmt(*item));
      }
      if (!items->values.empty()) {
        node->span = ast::join_spans(items->values.front()->span,
                                     items->values.back()->span);
      }
    }
    node->list_field("items", std::move(values));
    return node;
  }

  std::unique_ptr<Node> lower_name(const ast::Expr &expr,
                                   const std::string &ref_kind) {
    // `self` is the current method receiver as a first-class value. It is not
    // an ordinary binding (a bare name would lower to a name/const lookup that
    // cannot be resolved), so load it directly from the frame. This makes both
    // the receiver form (`self.method()`) and the value form (`f(self)`,
    // `blk(self)`) work; outside a method the frame self is null.
    if (string_value(expr, "name") == "self") {
      return make_node("HSelf", expr.span);
    }
    const binder::Reference *ref =
        find_reference(expr.span, string_value(expr, "name"),
                       string_value(expr, "syntax_context"), ref_kind);
    const auto *lexical_binding = ref && ref->resolved ? binding_for_id(ref->binding_id) : nullptr;
    // Macro-generated locals share call-site spans with external reads, but
    // retain their own hygienic lexical storage.
    const bool macro_local = lexical_binding && !lexical_binding->context.empty();
    if (!macro_local && notebook_options_ && notebook_options_->sheet_import &&
        notebook_options_->sheet_import(string_value(expr, "name"), expr.span)) {
      auto receiver = make_node("HLoadConst", expr.span);
      receiver->string_field("path", "notebook");
      auto node = make_node("HSend", expr.span);
      node->node_field("receiver", std::move(receiver));
      node->string_field("selector", "import_value");
      std::vector<std::unique_ptr<Node>> args;
      args.push_back(make_const_str(string_value(expr, "name"), expr.span));
      node->list_field("pos_args", std::move(args));
      node->list_field("kw_args", {});
      return node;
    }
    if (!macro_local && notebook_options_ != nullptr &&
        notebook_options_->external_read_descriptor) {
      const std::optional<std::uint32_t> descriptor =
          notebook_options_->external_read_descriptor(
              string_value(expr, "name"), expr.span);
      if (descriptor.has_value()) {
        auto node = make_node("HLoadNotebookSlot", expr.span);
        node->string_field("descriptor", std::to_string(*descriptor));
        return node;
      }
    }
    if (!macro_local && notebook_options_ != nullptr &&
        notebook_options_->external_read_constant_path) {
      const std::optional<std::string> path =
          notebook_options_->external_read_constant_path(
              string_value(expr, "name"), expr.span);
      if (path.has_value()) {
        auto node = make_node("HLoadConst", expr.span);
        node->string_field("path", *path);
        return node;
      }
    }
    if (ref == nullptr || !ref->resolved) {
      // Pattern matcher expressions are parsed from their preserved source
      // text after binding, so their synthetic spans have no Reference entry.
      // The binder has still recorded every local/capture they use on the
      // enclosing procedure. Recover that binding by hygienic name before
      // considering an implicit receiver send.
      if (std::unique_ptr<Node> fallback = lower_procedure_name_fallback(
              expr, string_value(expr, "name"),
              string_value(expr, "syntax_context"))) {
        return fallback;
      }
      // Lexical resolution always wins. Only a still-unresolved ordinary name
      // in an object method may fall back to a dynamic, zero-argument-callable
      // send to the current receiver. This deliberately shares the existing
      // bare-member path (`self.name`): inherited and included members resolve
      // through runtime linearization, while methods requiring arguments retain the
      // AMB_BARE_NON_NULLARY/ArgumentError behavior. Module/top-level
      // procedures have no object receiver and continue to produce an
      // unresolved-name/constant-path error.
      if (is_implicit_receiver_call(expr)) {
        auto node = make_node("HSend", expr.span);
        node->node_field("receiver", make_node("HSelf", expr.span));
        node->string_field("selector", string_value(expr, "name"));
        node->bool_field("property_access", true);
        node->list_field("pos_args", {});
        node->list_field("kw_args", {});
        return node;
      }
      auto node = make_node("HLoadName", expr.span);
      node->string_field("name", string_value(expr, "name"));
      return node;
    }
    const auto binding_it = bindings_by_id_.find(ref->binding_id);
    if (binding_it == bindings_by_id_.end()) {
      auto node = make_node("HLoadName", expr.span);
      node->string_field("name", string_value(expr, "name"));
      return node;
    }
    const binder::Binding &binding = *binding_it->second;
    if (binding.kind == "constant") {
      auto node = make_node("HLoadConst", expr.span);
      node->string_field("path", binding.name);
      return node;
    }
    if (binding.kind == "import_alias") {
      const std::string stdlib_path =
          import_alias_constant_path(binding);
      if (!stdlib_path.empty()) {
        auto node = make_node("HLoadConst", expr.span);
        node->string_field("path", stdlib_path);
        return node;
      }
    }
    if (binding_is_object_member(binding)) {
      auto node = make_node("HSend", expr.span);
      node->node_field("receiver", make_node("HSelf", expr.span));
      node->string_field("selector", binding.name);
      node->bool_field("property_access", true);
      node->list_field("pos_args", {});
      node->list_field("kw_args", {});
      return node;
    }
    const std::string slot = slot_for_binding(binding.id);
    if (!slot.empty()) {
      auto node = make_node("HLoadLocal", expr.span);
      node->string_field("slot", slot);
      if (binding_is_property(binding)) {
        auto call = make_node("HCall", expr.span);
        call->node_field("callable", std::move(node));
        call->list_field("pos_args", {});
        call->list_field("kw_args", {});
        return call;
      }
      return node;
    }
    const std::string capture_slot = capture_slot_for_binding(binding.id);
    if (!capture_slot.empty()) {
      auto node = make_node("HLoadCapture", expr.span);
      node->string_field("slot", capture_slot);
      if (binding_is_property(binding)) {
        auto call = make_node("HCall", expr.span);
        call->node_field("callable", std::move(node));
        call->list_field("pos_args", {});
        call->list_field("kw_args", {});
        return call;
      }
      return node;
    }
    if (binding.role == "function" || binding.role == "property") {
      // A module-level function/property referenced from a nested scope (e.g. a
      // method body) has no local slot or capture here. Emit a module-qualified
      // constant path so the runtime resolves it against the owning module's
      // persisted binding (module_bindings). A bare name would lower to a
      // single-segment LOOKUP_CONST that carries no module context and cannot
      // be resolved once multiple modules are linked in the native whole-graph
      // merge (it would fault as an unknown class path). Same-module functions
      // referenced from module scope keep their local-slot/capture lowering
      // above; only the cross-scope fallback needs qualifying.
      auto node = make_node("HLoadConst", expr.span);
      node->string_field("path", module_name_ + "." + binding.name);
      if (binding_is_property(binding)) {
        auto call = make_node("HCall", expr.span);
        call->node_field("callable", std::move(node));
        call->list_field("pos_args", {});
        call->list_field("kw_args", {});
        return call;
      }
      return node;
    }
    auto node = make_node("HLoadName", expr.span);
    node->string_field("name", string_value(expr, "name"));
    return node;
  }

  std::unique_ptr<Node> lower_index_tuple(const ast::ListField &indices,
                                          const lexer::Span &span,
                                          bool optional_flags = false) {
    auto tuple = make_node("HTupleLiteral", span);
    std::vector<std::unique_ptr<Node>> elements;
    elements.reserve(indices.values.size());
    for (const auto &item : indices.values) {
      elements.push_back(optional_flags
          ? make_bool_const(bool_value(*item, "optional"), item->span)
          : lower_expr(*node_field_required(*item, "index_expr")));
    }
    tuple->list_field("elements", std::move(elements));
    return tuple;
  }

  std::unique_ptr<Node> lower_conditional_assign(const ast::Expr &expr,
                                                 const ast::Expr &left,
                                                 const ast::Expr &right) {
    std::vector<std::unique_ptr<Node>> bindings;
    auto bind_temp = [&](std::unique_ptr<Node> value) {
      const std::string slot = allocate_temp_local(value->span);
      auto binding = make_node("HStoreLocal", value->span);
      binding->string_field("slot", slot);
      binding->node_field("expr", std::move(value));
      bindings.push_back(std::move(binding));
      return slot;
    };
    std::unique_ptr<Node> read;
    std::unique_ptr<Node> write;
    if (left.kind == "AstPostfixChain") {
      const ast::ListField *tails = list_field(left, "tails");
      const ast::Expr &tail = *tails->values.back();
      const std::string receiver_slot = bind_temp(
          lower_postfix_chain_with_limit(left, tails->values.size() - 1U));
      auto setter = make_node("HSend", expr.span);
      setter->node_field("receiver", make_load_local(receiver_slot, left.span));
      std::vector<std::unique_ptr<Node>> args;
      if (tail.kind == "AstTailIndex") {
        const std::string index_slot =
            bind_temp(lower_expr(*node_field_required(tail, "index_expr")));
        read = make_node("HIndex", left.span);
        read->node_field("receiver", make_load_local(receiver_slot, left.span));
        read->node_field("index_expr", make_load_local(index_slot, tail.span));
        read->bool_field("optional", true);
        setter->string_field("selector", "[]=");
        args.push_back(make_load_local(index_slot, tail.span));
      } else {
        read = make_node("HSend", left.span);
        read->node_field("receiver", make_load_local(receiver_slot, left.span));
        read->string_field("selector", string_value(tail, "name"));
        read->bool_field("property_access", true);
        read->list_field("pos_args", {});
        read->list_field("kw_args", {});
        setter->string_field("selector", string_value(tail, "name") + "=");
        setter->bool_field("property_assignment", true);
      }
      // Preserve the original RHS even when a user-defined setter returns
      // another value. These internal bindings must not update `$_`.
      const std::string value_slot = allocate_temp_local(right.span);
      auto value_binding = make_node("HStoreLocal", right.span);
      value_binding->string_field("slot", value_slot);
      value_binding->node_field("expr", lower_expr(right));
      args.push_back(make_load_local(value_slot, right.span));
      setter->list_field("pos_args", std::move(args));
      setter->list_field("kw_args", {});
      auto set_then_value = make_node("HLet", expr.span);
      set_then_value->node_field("binding", std::move(setter));
      set_then_value->node_field("body",
                                 make_load_local(value_slot, expr.span));
      write = make_node("HLet", expr.span);
      write->node_field("binding", std::move(value_binding));
      write->node_field("body", std::move(set_then_value));
    } else {
      read = lower_expr(left);
      auto assignment = ast::make_expr("AstAssign", expr.span);
      assignment->string_field("op", "=");
      assignment->node_field("left", ast::clone_expr(left));
      assignment->node_field("right", ast::clone_expr(right));
      write = lower_assign(*assignment);
    }
    const std::string old_slot = bind_temp(std::move(read));
    auto keep = make_load_local(old_slot, expr.span);
    // A notebook cell still publishes its output version when it retains a
    // previous cell's value, and initializes its local for later reads.
    if (write->kind == "HStoreNotebookSlot") {
      const Node *local = node_field(*write, "expr");
      if (local != nullptr && local->kind == "HStoreLocal") {
        auto store = make_node("HStoreLocal", expr.span);
        store->string_field("slot", string_value(*local, "slot"));
        store->node_field("expr", std::move(keep));
        auto publish = make_node("HStoreNotebookSlot", expr.span);
        publish->string_field("descriptor", string_value(*write, "descriptor"));
        publish->node_field("expr", std::move(store));
        keep = std::move(publish);
      }
    }
    auto condition = make_load_local(old_slot, left.span);
    if (string_value(expr, "op") == "?=") {
      auto is_null = make_node("HIsNull", left.span);
      is_null->node_field("expr", std::move(condition));
      condition = std::move(is_null);
    } else {
      std::swap(write, keep);
    }
    auto branch = make_node("HIf", expr.span);
    branch->node_field("cond", std::move(condition));
    branch->node_field("then_body", make_expr_body(std::move(write)));
    branch->node_field("else_body", make_expr_body(std::move(keep)));
    std::unique_ptr<Node> result = std::move(branch);
    for (auto it = bindings.rbegin(); it != bindings.rend(); ++it) {
      auto let = make_node("HLet", expr.span);
      let->node_field("binding", std::move(*it));
      let->node_field("body", std::move(result));
      result = std::move(let);
    }
    return result;
  }

  std::unique_ptr<Node> lower_assign(const ast::Expr &expr) {
    const ast::Expr *left = node_field(expr, "left");
    const ast::Expr *right = node_field(expr, "right");
    if (left == nullptr || right == nullptr) {
      auto node = make_node("HUnsupported", expr.span);
      node->string_field("source_kind", expr.kind);
      return node;
    }

    const std::string assign_op = string_value(expr, "op");
    if (assign_op == "?=" || assign_op == "or=") {
      return lower_conditional_assign(expr, *left, *right);
    }
    const bool compound = assign_op != "=";
    const std::string binary_op =
        compound ? compound_assignment_binary_op(assign_op) : "";
    if (compound && binary_op.empty()) {
      auto node = make_node("HUnsupported", expr.span);
      node->string_field("source_kind", "assign-op:" + assign_op);
      return node;
    }
    auto lower_assigned_value = [&]() {
      if (!compound) {
        return lower_expr(*right);
      }
      auto send = make_node("HSend", expr.span);
      send->node_field("receiver", lower_expr(*left));
      send->string_field("selector", binary_op);
      std::vector<std::unique_ptr<Node>> pos_args;
      pos_args.push_back(lower_expr(*right));
      send->list_field("pos_args", std::move(pos_args));
      send->list_field("kw_args", {});
      return send;
    };

    if (left->kind == "AstName") {
      const binder::Reference *ref =
          find_reference(left->span, string_value(*left, "name"),
                         string_value(*left, "syntax_context"), "write");
      const std::string slot = ref != nullptr && ref->resolved
                                   ? slot_for_binding(ref->binding_id)
                                   : "";
      const std::string capture_slot =
          ref != nullptr && ref->resolved
              ? capture_slot_for_binding(ref->binding_id)
              : "";
      if (!capture_slot.empty()) {
        auto node = make_node("HStoreCapture", expr.span);
        node->string_field("slot", capture_slot);
        node->node_field("expr", lower_assigned_value());
        return node;
      }
      auto node = make_node("HStoreLocal", expr.span);
      node->string_field("slot",
                         slot.empty() ? string_value(*left, "name") : slot);
      node->node_field("expr", lower_assigned_value());
      if (string_value(*left, "syntax_context").empty() &&
          notebook_options_ != nullptr &&
          current_proc_ != nullptr &&
          procedures_[current_proc_->procedure_index].kind == "notebook_cell" &&
          notebook_options_->declared_write_descriptor) {
        const std::optional<std::uint32_t> descriptor =
            notebook_options_->declared_write_descriptor(
                string_value(*left, "name"));
        if (descriptor.has_value()) {
          auto publish = make_node("HStoreNotebookSlot", expr.span);
          publish->string_field("descriptor", std::to_string(*descriptor));
          publish->node_field("expr", std::move(node));
          return publish;
        }
      }
      return node;
    }
    if (left->kind == "AstIvar") {
      auto node = make_node("HStoreIvar", expr.span);
      node->string_field("name", string_value(*left, "name"));
      node->node_field("expr", lower_assigned_value());
      return node;
    }
    if (left->kind == "AstCvar") {
      auto node = make_node("HStoreCvar", expr.span);
      node->string_field("name", string_value(*left, "name"));
      node->node_field("expr", lower_assigned_value());
      return node;
    }
    if (compound) {
      auto node = make_node("HUnsupported", expr.span);
      node->string_field("source_kind", "compound_assign:" + left->kind);
      return node;
    }
    if (left->kind == "AstPostfixChain") {
      const ast::ListField *tails = list_field(*left, "tails");
      if (tails != nullptr && !tails->values.empty()) {
        const ast::Expr &last_tail = *tails->values.back();
        if (last_tail.kind == "AstTailDotMember") {
          auto node = make_node("HSend", expr.span);
          node->node_field("receiver", lower_postfix_chain_with_limit(
                                           *left, tails->values.size() - 1U));
          node->string_field("selector", string_value(last_tail, "name") + "=");
          node->bool_field("property_assignment", true);
          std::vector<std::unique_ptr<Node>> pos_args;
          pos_args.push_back(lower_expr(*right));
          node->list_field("pos_args", std::move(pos_args));
          node->list_field("kw_args", {});
          return node;
        }
        if (last_tail.kind == "AstTailIndex" &&
            !bool_value(last_tail, "optional")) {
          if (const ast::ListField *indices = list_field(last_tail, "indices")) {
            auto setter = make_node("HSend", expr.span);
            setter->node_field("receiver", lower_postfix_chain_with_limit(
                                              *left, tails->values.size() - 1U));
            setter->string_field("selector", "set_indices!");
            std::vector<std::unique_ptr<Node>> args;
            args.push_back(lower_index_tuple(*indices, last_tail.span));
            const std::string value_slot = allocate_temp_local(right->span);
            auto value = make_node("HStoreLocal", right->span);
            value->string_field("slot", value_slot);
            value->node_field("expr", lower_expr(*right));
            args.push_back(std::move(value));
            setter->list_field("pos_args", std::move(args));
            setter->list_field("kw_args", {});
            auto assignment = make_node("HLet", expr.span);
            assignment->node_field("binding", std::move(setter));
            assignment->node_field("body", make_load_local(value_slot, expr.span));
            return assignment;
          }
          const ast::Expr *index_expr = node_field(last_tail, "index_expr");
          if (index_expr == nullptr) {
            auto node = make_node("HUnsupported", expr.span);
            node->string_field("source_kind", "assign:index-missing");
            return node;
          }
          auto node = make_node("HSend", expr.span);
          node->node_field("receiver", lower_postfix_chain_with_limit(
                                           *left, tails->values.size() - 1U));
          node->string_field("selector", "[]=");
          std::vector<std::unique_ptr<Node>> pos_args;
          pos_args.push_back(lower_expr(*index_expr));
          pos_args.push_back(lower_expr(*right));
          node->list_field("pos_args", std::move(pos_args));
          node->list_field("kw_args", {});
          return node;
        }
      }
    }

    auto node = make_node("HUnsupported", expr.span);
    node->string_field("source_kind", "assign:" + left->kind);
    return node;
  }

  std::unique_ptr<Node> lower_pattern_assign(const ast::Expr &expr) {
    auto node = make_node("HPatternAssign", expr.span);
    std::unique_ptr<Node> pattern_node =
        pattern::parse_pattern_text(string_value(expr, "pattern"), expr.span);
    std::unique_ptr<Node> compiled_pattern =
        pattern::compile_pattern_ir(*pattern_node);
    attach_pattern_matcher_exprs(compiled_pattern.get());
    node->node_field("pattern", std::move(pattern_node));
    node->node_field("compiled_pattern", std::move(compiled_pattern));
    node->node_field("value", lower_expr(*node_field_required(expr, "right")));
    node->string_field("fail_mode", "match_error");
    return node;
  }

  bool contains_block_break(const Node &node, unsigned loops = 0) {
    if (node.kind == "HClosure")
      return false;
    if (node.kind == "HLoop")
      ++loops;
    if (node.kind == "HBreak" && loops == 0)
      return true;
    for (const auto &field : node.node_fields)
      if (field.value && contains_block_break(*field.value, loops))
        return true;
    for (const auto &field : node.list_fields)
      for (const auto &item : field.values)
        if (contains_block_break(*item, loops))
          return true;
    return false;
  }

  // Scoped breaks use a private, fresh identity tag and the existing unwind
  // machinery. No user catch can name this tag; ensure and nonlocal return
  // retain their ordinary behavior. Native loops and nested closures keep
  // their own control-flow contracts.
  bool rewrite_scoped_breaks(Node &node, const std::string &capture,
                             unsigned loops = 0, bool effect = true) {
    if (node.kind == "HClosure")
      return false;
    if (node.kind == "HLoop")
      ++loops;
    if (node.kind == "HBreak" && loops == 0) {
      if (effect && node_field(node, "value")) {
        node.bool_field("effect_only", true);
      } else {
        node.kind = "HScopedBreak";
        auto tag = make_node("HLoadCapture", node.span);
        tag->string_field("slot", capture);
        node.node_field("tag", std::move(tag));
        if (!node_field(node, "value"))
          node.node_field("value", make_null_const(node.span));
      }
      return true;
    }
    bool found = false;
    for (auto &field : node.node_fields)
      if (field.value)
        found = rewrite_scoped_breaks(*field.value, capture, loops, effect) ||
                found;
    for (auto &field : node.list_fields)
      for (auto &item : field.values)
        found = rewrite_scoped_breaks(*item, capture, loops, effect) || found;
    return found;
  }

  std::unique_ptr<Node> let_local(const std::string &slot,
                                  std::unique_ptr<Node> value,
                                  std::unique_ptr<Node> body) {
    auto let = make_node("HLet", body->span);
    auto store = make_node("HStoreLocal", value->span);
    store->string_field("slot", slot);
    store->node_field("expr", std::move(value));
    let->node_field("binding", std::move(store));
    let->node_field("body", std::move(body));
    return let;
  }

  std::unique_ptr<Node> load_capture(const std::string &slot,
                                     const lexer::Span &span) {
    auto node = make_node("HLoadCapture", span);
    node->string_field("slot", slot);
    return node;
  }

  // Append the ordinal to the *argument packet*, without packing the values
  // yielded by Map/custom each into an artificial pair. The adapter uses a
  // rest parameter and forwards all original positional args unchanged.
  std::unique_ptr<Node> index_iterator_block(std::unique_ptr<Node> send) {
    Node *block = nullptr;
    for (auto &field : send->node_fields)
      if (field.name == "block")
        block = field.value.get();
    if (!block)
      return send;
    const auto span = send->span;
    const auto receiver_slot = allocate_temp_local(span);
    const auto block_slot = allocate_temp_local(span);
    const auto index_slot = allocate_temp_local(span);
    std::unique_ptr<Node> receiver;
    for (auto &field : send->node_fields)
      if (field.name == "receiver") {
        receiver = std::move(field.value);
        field.value = make_load_local(receiver_slot, span);
        break;
      }
    Procedure adapter;
    adapter.id = "p" + std::to_string(procedures_.size());
    adapter.name = "__with_index__";
    if (block->kind == "HClosure")
      for (const auto &original : procedures_)
        if (original.id == string_value(*block, "procedure"))
          adapter.scoped_break_block = original.scoped_break_block;
    adapter.kind = "closure";
    adapter.owner = adapter.name;
    adapter.span = span;
    adapter.signature = make_node("HSignature", span);
    auto rest = make_node("HParam", span);
    rest->string_field("kind", "rest");
    rest->string_field("local_name", "__args");
    rest->string_field("external_name", "__args");
    std::vector<std::unique_ptr<Node>> params;
    params.push_back(std::move(rest));
    adapter.signature->list_field("params", std::move(params));
    adapter.locals = {{"l0", "__args", "param", "synthetic", span},
                      {"l1", "__index", "temp", "synthetic", span}};
    adapter.captures = {
        {"u0", "__block", "value", block_slot, "__block", span},
        {"u1", "__ordinal", "value", index_slot, "__ordinal", span}};
    std::vector<std::unique_ptr<Node>> body;
    auto save = make_node("HStoreLocal", span);
    save->string_field("slot", "l1");
    save->node_field("expr", load_capture("u1", span));
    body.push_back(std::move(save));
    auto add = make_node("HSend", span);
    add->string_field("selector", "+");
    add->node_field("receiver", load_capture("u1", span));
    auto one = make_node("HConst", span);
    one->string_field("token", "INTEGER");
    one->string_field("value", "1");
    std::vector<std::unique_ptr<Node>> add_args;
    add_args.push_back(std::move(one));
    add->list_field("pos_args", std::move(add_args));
    add->list_field("kw_args", {});
    auto increment = make_node("HStoreCapture", span);
    increment->string_field("slot", "u1");
    increment->node_field("expr", std::move(add));
    body.push_back(std::move(increment));
    auto call = make_node("HCall", span);
    call->node_field("callable", load_capture("u0", span));
    auto spread = make_node("HCallArgSpread", span);
    spread->node_field("expr", make_load_local("l0", span));
    std::vector<std::unique_ptr<Node>> args;
    args.push_back(std::move(spread));
    args.push_back(make_load_local("l1", span));
    call->list_field("pos_args", std::move(args));
    call->list_field("kw_args", {});
    auto result = make_node("HLastSet", span);
    result->node_field("expr", std::move(call));
    body.push_back(std::move(result));
    adapter.body = make_node("HSeq", span);
    adapter.body->list_field("items", std::move(body));
    const auto id = adapter.id;
    procedures_.push_back(std::move(adapter));
    auto wrapper = make_node("HClosure", span);
    wrapper->string_field("procedure", id);
    wrapper->list_field("captures", build_capture_nodes_for_procedure(id));
    std::unique_ptr<Node> original;
    for (auto &field : send->node_fields)
      if (field.name == "block") {
        original = std::move(field.value);
        field.value = std::move(wrapper);
        break;
      }
    auto zero = make_node("HConst", span);
    zero->string_field("token", "INTEGER");
    zero->string_field("value", "0");
    auto indexed =
        let_local(block_slot, std::move(original),
                  let_local(index_slot, std::move(zero), std::move(send)));
    return let_local(receiver_slot, std::move(receiver), std::move(indexed));
  }

  std::unique_ptr<Node> finish_iterator_send(std::unique_ptr<Node> send,
                                             bool indexed = false) {
    const auto span = send->span;
    const auto selector = string_value(*send, "selector");
    Node *block = nullptr;
    for (auto &field : send->node_fields)
      if (field.name == "block")
        block = field.value.get();
    std::vector<Node *> blocks;
    if (block)
      blocks.push_back(block);
    if (auto *kwargs = mutable_list_field(*send, "kw_args"))
      for (auto &arg : kwargs->values)
        if (bool_value(*arg, "source_multiblock"))
          for (auto &field : arg->node_fields)
            if (field.name == "value" && field.value)
              blocks.push_back(field.value.get());
    std::string tag_slot;
    // Ruby owns its foreign break boundary; forwarded blocks keep their
    // original lexical target. Every other direct call-site block is scoped.
    const bool effect = selector == "for_each" || selector == "times";
    static const std::set<std::string> chainable_selectors = {
        "each",     "map",        "select",          "reject",
        "flat_map", "filter_map", "reduce",          "find",
        "detect",   "find_index", "find_with_index", "any?",
        "all?",     "none?",      "take_while",      "drop_while",
        "sort",     "sort_by",    "group",           "partition",
        "count",    "counts",     "tally",           "uniq",
        "min",      "max",        "min_by",          "max_by",
        "sum",      "product",    "transformed",     "transformed_keys",
        "transformed_values",     "transform!",      "transform_keys!",
        "transform_values!"};
    const bool chainable = chainable_selectors.count(selector) != 0;
    for (auto *block : blocks) {
      if (chainable && block && block->kind == "HClosure") {
        for (auto &procedure : procedures_)
          if (procedure.id == string_value(*block, "procedure") &&
              contains_block_break(*procedure.body)) {
            procedure.scoped_break_block = true;
            const auto *receiver = node_field(*send, "receiver");
            if (receiver && (receiver->kind == "HListLiteral" ||
                             receiver->kind == "HTupleLiteral" ||
                             receiver->kind == "HSetLiteral" ||
                             receiver->kind == "HMapLiteral"))
              send->bool_field("forbidden_block_break", true);
          }
      }
      if (!chainable && selector != "rbcall" && block &&
          block->kind == "HClosure") {
        const auto id = string_value(*block, "procedure");
        for (auto &procedure : procedures_)
          if (procedure.id == id) {
            const auto capture =
                "u" + std::to_string(procedure.captures.size());
            if (rewrite_scoped_breaks(*procedure.body, capture, 0, effect)) {
              procedure.scoped_break_block = !effect;
              if (tag_slot.empty())
                tag_slot = allocate_temp_local(span);
              procedure.captures.push_back({capture, "__scoped_break", "value",
                                            tag_slot, "__scoped_break", span});
              auto captured = make_node("HCapture", span);
              captured->string_field("slot", capture);
              captured->string_field("source_kind", "value");
              captured->string_field("source_slot", tag_slot);
              mutable_list_field(*block, "captures")
                  ->values.push_back(std::move(captured));
            }
            break;
          }
      }
    }
    if (indexed)
      send = index_iterator_block(std::move(send));
    if (tag_slot.empty())
      return send;
    Procedure tag;
    tag.id = "p" + std::to_string(procedures_.size());
    tag.name = "__scoped_break_tag__";
    tag.owner = tag.name;
    tag.kind = "closure";
    tag.span = span;
    tag.signature = make_node("HSignature", span);
    tag.signature->list_field("params", {});
    tag.body = make_expr_body(make_null_const(span));
    const auto id = tag.id;
    procedures_.push_back(std::move(tag));
    auto identity = make_node("HClosure", span);
    identity->string_field("procedure", id);
    identity->list_field("captures", {});
    auto guarded = make_node("HCatch", span);
    guarded->node_field("tag", make_load_local(tag_slot, span));
    guarded->node_field("body", make_expr_body(std::move(send)));
    auto enter = make_node("HBreakScope", span);
    enter->bool_field("active", true);
    enter->node_field("tag", make_load_local(tag_slot, span));
    auto leave = make_node("HBreakScope", span);
    leave->bool_field("active", false);
    leave->node_field("tag", make_load_local(tag_slot, span));
    auto cleanup = make_node("HTry", span);
    cleanup->bool_field("has_ensure", true);
    cleanup->list_field("rescues", {});
    cleanup->node_field("body", make_expr_body(std::move(guarded)));
    cleanup->node_field("ensure_body", make_expr_body(std::move(leave)));
    // Activation is compiler state, not a source statement: preserve $_ while
    // evaluating the receiver, arguments and block of the accepting call.
    auto activation = make_node("HLet", span);
    activation->node_field("binding", std::move(enter));
    activation->node_field("body", std::move(cleanup));
    return let_local(tag_slot, std::move(identity), std::move(activation));
  }

  std::unique_ptr<Node> lower_postfix_chain(const ast::Expr &expr) {
    const ast::ListField *tails = list_field(expr, "tails");
    return lower_postfix_chain_with_limit(
        expr, tails == nullptr ? 0U : tails->values.size());
  }

  std::unique_ptr<Node> lower_postfix_chain_with_limit(const ast::Expr &expr,
                                                       std::size_t tail_limit) {
    const ast::Expr *base = node_field(expr, "base");
    const ast::ListField *tails = list_field(expr, "tails");
    if (base == nullptr) {
      auto node = make_node("HUnsupported", expr.span);
      node->string_field("source_kind", expr.kind);
      return node;
    }
    const bool explicit_call = tail_limit != 0U && tails != nullptr &&
        (tails->values.front()->kind == "AstTailCall" ||
         tails->values.front()->kind == "AstTailDotCall" ||
         tails->values.front()->kind == "AstTailSafeCall" ||
         tails->values.front()->kind == "AstTailBlockSuffix" ||
         tails->values.front()->kind == "AstTailMultiblockSuffix");
    const ast::Expr *target = base;
    if (explicit_call)
      while (target->kind == "AstGroup")
        target = node_field_required(*target, "expr");
    std::unique_ptr<Node> current = explicit_call && target->kind == "AstName"
        ? lower_name(*target, "name") : lower_expr(*base);
    return lower_postfix_tails(base, tails, 0, tail_limit, std::move(current));
  }

  std::unique_ptr<Node> lower_postfix_tails(
      const ast::Expr *base, const ast::ListField *tails,
      std::size_t tail_begin, std::size_t tail_limit,
      std::unique_ptr<Node> current, bool skip_first_guard = false) {
    if (tails == nullptr) {
      return current;
    }
    const std::size_t tail_count = std::min(tail_limit, tails->values.size());

    std::size_t i = tail_begin;
    while (i < tail_count) {
      const ast::Expr &tail = *tails->values[i];
      const ast::Expr *condition = node_field(tail, "condition");
      if (condition != nullptr && !(skip_first_guard && i == tail_begin)) {
        const std::size_t end = std::min(
            tail_count, i + static_cast<std::size_t>(
                std::stoull(string_value(tail, "guard_tail_count"))));
        const lexer::Span &last = tails->values[end - 1]->span;
        const lexer::Span span = ast::join_spans(
            current->span, condition->span.end.offset > last.end.offset
                               ? condition->span : last);
        const std::string slot = allocate_temp_local(current->span);
        auto binding = make_node("HStoreLocal", current->span);
        binding->string_field("slot", slot);
        binding->node_field("expr", std::move(current));
        auto applied = lower_postfix_tails(
            base, tails, i, end, make_load_local(slot, span), true);
        auto skipped = make_load_local(slot, span);
        auto branch = make_node("HIf", span);
        branch->node_field("cond", lower_condition(
                                       *node_field_required(*condition, "expr")));
        if (string_value(*condition, "kind") == "unless") {
          std::swap(applied, skipped);
        }
        branch->node_field("then_body", make_expr_body(std::move(applied)));
        branch->node_field("else_body", make_expr_body(std::move(skipped)));
        // HLet sequences an internal binding without changing user-visible $_.
        // Both backends lower it to an ordinary store followed by the body.
        auto let = make_node("HLet", span);
        let->node_field("binding", std::move(binding));
        let->node_field("body", std::move(branch));
        current = std::move(let);
        i = end;
        continue;
      }
      if (i == 0 && tail.kind == "AstTailCall" && is_builtin_send_base(*base)) {
        std::unique_ptr<Node> block;
        const ast::Expr *multiblock_tail = nullptr;
        if (i + 1 < tail_count &&
            tails->values[i + 1]->kind == "AstTailBlockSuffix") {
          block = lower_block_suffix(*tails->values[i + 1]);
          ++i;
        } else if (i + 1 < tail_count &&
                   tails->values[i + 1]->kind == "AstTailMultiblockSuffix") {
          multiblock_tail = tails->values[i + 1].get();
          ++i;
        }
        std::unique_ptr<Node> lowered =
            lower_builtin_send_call(*base, tail, std::move(block));
        if (lowered) {
          if (multiblock_tail != nullptr) {
            std::vector<std::unique_ptr<Node>> multiblock_args;
            append_multiblock_keyword_args(*multiblock_tail, &multiblock_args);
            ast::ListField *kw_args = mutable_list_field(*lowered, "kw_args");
            if (kw_args != nullptr) {
              for (std::unique_ptr<Node> &arg : multiblock_args) {
                kw_args->values.push_back(std::move(arg));
              }
            }
            lowered->bool_field("source_multiblock", true);
            lowered->span =
                ast::join_spans(lowered->span, multiblock_tail->span);
          }
          current = finish_iterator_send(std::move(lowered));
          ++i;
          continue;
        }
      }
      if (tail.kind == "AstTailDotMember" || tail.kind == "AstTailSafeMember") {
        const bool safe = tail.kind == "AstTailSafeMember";
        std::string selector = string_value(tail, "name");
        bool indexed_iterator = false;
        if (!safe && selector == "with_index" && current->kind == "HSend" &&
            bool_value(*current, "property_access") &&
            !node_field(*current, "block")) {
          const auto target = string_value(*current, "selector");
          if (target == "for_each" || target == "find" ||
              target == "find_index" || target == "find_with_index" ||
              target == "each" || target == "map") {
            selector = target;
            std::unique_ptr<Node> original_receiver;
            for (auto &field : current->node_fields)
              if (field.name == "receiver") {
                original_receiver = std::move(field.value);
                break;
              }
            current = std::move(original_receiver);
            indexed_iterator = true;
          }
        }
        std::vector<std::unique_ptr<Node>> pos_args;
        std::vector<std::unique_ptr<Node>> kw_args;
        std::unique_ptr<Node> block;
        bool has_explicit_call = false;
        bool has_block_suffix = false;
        bool has_multiblock_suffix = false;
        if (i + 1 < tail_count && tails->values[i + 1]->kind == "AstTailCall") {
          collect_call_args(*tails->values[i + 1], &pos_args, &kw_args, &block);
          has_explicit_call = true;
          ++i;
        }
        if (i + 1 < tail_count &&
            tails->values[i + 1]->kind == "AstTailBlockSuffix") {
          block = lower_block_suffix(*tails->values[i + 1]);
          has_block_suffix = true;
          ++i;
        } else if (i + 1 < tail_count &&
                   tails->values[i + 1]->kind == "AstTailMultiblockSuffix") {
          append_multiblock_keyword_args(*tails->values[i + 1], &kw_args);
          has_multiblock_suffix = true;
          ++i;
        }
        const lexer::Span node_span = ast::join_spans(
            current->span,
            has_multiblock_suffix ? tails->values[i]->span : tail.span);
        std::unique_ptr<Node> guard_base;
        std::unique_ptr<Node> receiver;
        std::string temp_slot;
        if (safe) {
          guard_base = std::move(current);
          temp_slot = allocate_temp_local(guard_base->span);
          receiver = make_load_local(temp_slot, guard_base->span);
        } else {
          receiver = std::move(current);
        }
        auto node = make_node("HSend", node_span);
        node->node_field("receiver", std::move(receiver));
        node->string_field("selector", selector);
        if (!has_explicit_call && !has_block_suffix && !has_multiblock_suffix) {
          node->bool_field("property_access", true);
        }
        if (has_multiblock_suffix) {
          node->bool_field("source_multiblock", true);
        }
        node->list_field("pos_args", std::move(pos_args));
        node->list_field("kw_args", std::move(kw_args));
        if (block) {
          node->node_field("block", std::move(block));
        }
        std::unique_ptr<Node> lowered = finish_iterator_send(
            lower_kernel_watch_send(*base, std::move(node)), indexed_iterator);
        current = safe ? wrap_safe_guard(std::move(guard_base), temp_slot,
                                         std::move(lowered), node_span)
                       : std::move(lowered);
        ++i;
        continue;
      }
      if (tail.kind == "AstTailCall" || tail.kind == "AstTailSafeCall" ||
          tail.kind == "AstTailDotCall") {
        const bool safe = tail.kind == "AstTailSafeCall";
        std::vector<std::unique_ptr<Node>> pos_args;
        std::vector<std::unique_ptr<Node>> kw_args;
        std::unique_ptr<Node> block;
        if (!safe && tail.kind == "AstTailCall" && i == 0 &&
            is_implicit_receiver_call(*base)) {
          const ast::Expr *multiblock_tail = nullptr;
          if (i + 1 < tail_count &&
              tails->values[i + 1]->kind == "AstTailBlockSuffix") {
            block = lower_block_suffix(*tails->values[i + 1]);
            ++i;
          } else if (i + 1 < tail_count &&
                     tails->values[i + 1]->kind == "AstTailMultiblockSuffix") {
            multiblock_tail = tails->values[i + 1].get();
            ++i;
          }
          current = lower_implicit_receiver_send(*base, tail, std::move(block));
          if (multiblock_tail != nullptr) {
            std::vector<std::unique_ptr<Node>> multiblock_args;
            append_multiblock_keyword_args(*multiblock_tail, &multiblock_args);
            ast::ListField *lowered_kw_args =
                mutable_list_field(*current, "kw_args");
            if (lowered_kw_args != nullptr) {
              for (std::unique_ptr<Node> &arg : multiblock_args) {
                lowered_kw_args->values.push_back(std::move(arg));
              }
            }
            current->bool_field("source_multiblock", true);
            current->span =
                ast::join_spans(current->span, multiblock_tail->span);
            current = finish_iterator_send(std::move(current));
          }
          ++i;
          continue;
        }
        collect_call_args(tail, &pos_args, &kw_args, &block);
        bool source_multiblock = false;
        if (i + 1 < tail_count &&
            tails->values[i + 1]->kind == "AstTailBlockSuffix") {
          block = lower_block_suffix(*tails->values[i + 1]);
          ++i;
        } else if (i + 1 < tail_count &&
                   tails->values[i + 1]->kind == "AstTailMultiblockSuffix") {
          source_multiblock =
              append_multiblock_keyword_args(*tails->values[i + 1], &kw_args);
          ++i;
        }
        const lexer::Span node_span = ast::join_spans(
            current->span,
            source_multiblock ? tails->values[i]->span : tail.span);
        std::unique_ptr<Node> guard_base;
        std::unique_ptr<Node> callable;
        std::string temp_slot;
        if (safe) {
          guard_base = std::move(current);
          temp_slot = allocate_temp_local(guard_base->span);
          callable = make_load_local(temp_slot, guard_base->span);
        } else {
          callable = std::move(current);
        }
        auto node = make_node("HCall", node_span);
        node->node_field("callable", std::move(callable));
        node->list_field("pos_args", std::move(pos_args));
        node->list_field("kw_args", std::move(kw_args));
        if (source_multiblock) {
          node->bool_field("source_multiblock", true);
        }
        if (block) {
          node->node_field("block", std::move(block));
        }
        auto lowered = finish_iterator_send(std::move(node));
        current = safe ? wrap_safe_guard(std::move(guard_base), temp_slot,
                                         std::move(lowered), node_span)
                       : std::move(lowered);
        ++i;
        continue;
      }
      if (tail.kind == "AstTailIndex" || tail.kind == "AstTailSafeIndex") {
        const bool safe = tail.kind == "AstTailSafeIndex";
        const lexer::Span node_span = ast::join_spans(current->span, tail.span);
        std::unique_ptr<Node> guard_base;
        std::unique_ptr<Node> receiver;
        std::string temp_slot;
        if (safe) {
          guard_base = std::move(current);
          temp_slot = allocate_temp_local(guard_base->span);
          receiver = make_load_local(temp_slot, guard_base->span);
        } else {
          receiver = std::move(current);
        }
        const ast::ListField *indices = list_field(tail, "indices");
        auto node = make_node(indices ? "HSend" : "HIndex", node_span);
        node->node_field("receiver", std::move(receiver));
        if (indices != nullptr) {
          std::vector<std::unique_ptr<Node>> args;
          args.push_back(lower_index_tuple(*indices, tail.span));
          args.push_back(bool_value(tail, "optional")
              ? lower_index_tuple(*indices, tail.span, true)
              : make_null_const(tail.span));
          node->string_field("selector", "index_many");
          node->list_field("pos_args", std::move(args));
          node->list_field("kw_args", {});
        } else {
          if (bool_value(tail, "optional")) node->bool_field("optional", true);
          if (const ast::Expr *index_expr = node_field(tail, "index_expr")) {
            node->node_field("index_expr", lower_expr(*index_expr));
          }
        }
        current = safe ? wrap_safe_guard(std::move(guard_base), temp_slot,
                                         std::move(node), node_span)
                       : std::move(node);
        ++i;
        continue;
      }
      if (tail.kind == "AstTailBlockSuffix") {
        const lexer::Span node_span = ast::join_spans(current->span, tail.span);
        auto node = make_node("HCall", node_span);
        node->node_field("callable", std::move(current));
        node->list_field("pos_args", {});
        node->list_field("kw_args", {});
        node->node_field("block", lower_block_suffix(tail));
        current = finish_iterator_send(std::move(node));
        ++i;
        continue;
      }
      ++i;
    }

    return current;
  }

  const binder::Binding *
  implicit_receiver_member_binding(const ast::Expr &base) const {
    if (base.kind != "AstName") {
      return nullptr;
    }
    const std::string name = string_value(base, "name");
    if (name == "self") {
      return nullptr;
    }
    const binder::Reference *ref = find_reference(
        base.span, name, string_value(base, "syntax_context"), "name");
    if (ref == nullptr || !ref->resolved) {
      return nullptr;
    }
    const binder::Binding *binding = binding_for_id(ref->binding_id);
    return binding != nullptr && binding_is_object_member(*binding) ? binding
                                                                    : nullptr;
  }

  bool is_implicit_receiver_call(const ast::Expr &base) const {
    if (implicit_receiver_member_binding(base) != nullptr) {
      return true;
    }
    if (current_proc_ == nullptr || !current_proc_->has_object_receiver ||
        base.kind != "AstName") {
      return false;
    }
    const std::string name = string_value(base, "name");
    if (name.empty() || name == "self" ||
        binder::is_native_prelude_name(name) ||
        (name.front() >= 'A' && name.front() <= 'Z')) {
      return false;
    }
    const binder::Reference *ref = find_reference(
        base.span, name, string_value(base, "syntax_context"), "name");
    return ref == nullptr || !ref->resolved;
  }

  bool binding_is_object_member(const binder::Binding &binding) const {
    if (!binding_is_member(binding) || binding.scope_index < 0 ||
        static_cast<std::size_t>(binding.scope_index) >= graph_.scopes.size()) {
      return false;
    }
    const std::string &scope_kind = graph_.scopes[binding.scope_index].kind;
    return scope_kind == "class" || scope_kind == "mixin";
  }

  std::unique_ptr<Node>
  lower_implicit_receiver_send(const ast::Expr &base, const ast::Expr &tail,
                               std::unique_ptr<Node> block = nullptr) {
    const binder::Binding *binding = implicit_receiver_member_binding(base);
    std::vector<std::unique_ptr<Node>> pos_args;
    std::vector<std::unique_ptr<Node>> kw_args;
    collect_call_args(tail, &pos_args, &kw_args, &block);
    const bool super_call = binding == nullptr && string_value(base, "name") == "super";
    if (super_call) {
      // Encode lexical ownership as a class value, so linking relocates it like
      // every other class reference. Closures retain the enclosing method's
      // scope, even after its activation returns or dispatch starts on a child.
      int scope = current_proc_->scope_index;
      int method = -1, owner = -1;
      while (scope >= 0) {
        const auto &candidate = graph_.scopes[scope];
        const int parent = candidate.parent_index;
        if ((candidate.kind == "function" || candidate.kind == "class_method") && parent >= 0 &&
            (graph_.scopes[parent].kind == "class" || graph_.scopes[parent].kind == "mixin")) {
          method = scope; owner = parent; break;
        }
        scope = parent;
      }
      if (owner < 0) {
        auto unsupported = make_node("HUnsupported", base.span);
        unsupported->string_field("source_kind", "super outside an object method");
        return unsupported;
      }
      auto class_ref = make_node("HLoadName", base.span);
      class_ref->string_field("name", graph_.scopes[owner].owner);
      pos_args.insert(pos_args.begin(), make_const_str(graph_.scopes[method].owner, base.span));
      pos_args.insert(pos_args.begin(), std::move(class_ref));
    }
    auto node = make_node("HSend", ast::join_spans(base.span, tail.span));
    node->node_field("receiver", make_node("HSelf", base.span));
    node->string_field("selector", super_call ? "__super_dispatch__" : binding != nullptr
                                       ? binding->name
                                       : string_value(base, "name"));
    node->list_field("pos_args", std::move(pos_args));
    node->list_field("kw_args", std::move(kw_args));
    if (block) {
      node->node_field("block", std::move(block));
    }
    return finish_iterator_send(std::move(node));
  }

  bool is_builtin_send_base(const ast::Expr &base) const {
    if (base.kind != "AstName" || string_value(base, "name") != "send") {
      return false;
    }
    const binder::Reference *ref = find_reference(
        base.span, "send", string_value(base, "syntax_context"), "name");
    return ref == nullptr || !ref->resolved;
  }

  std::unique_ptr<Node> lower_builtin_send_call(const ast::Expr &base,
                                                const ast::Expr &tail,
                                                std::unique_ptr<Node> block) {
    const ast::ListField *args = list_field(tail, "args");
    if (args == nullptr || args->values.size() < 2) {
      return nullptr;
    }
    if (args->values[0]->kind == "AstKeywordArg" ||
        args->values[0]->kind == "AstKeywordSpreadArg" ||
        args->values[0]->kind == "AstSpreadArg" ||
        args->values[1]->kind == "AstKeywordArg" ||
        args->values[1]->kind == "AstKeywordSpreadArg" ||
        args->values[1]->kind == "AstSpreadArg") {
      return nullptr;
    }

    const ast::Expr &receiver_arg = *args->values[0];
    const ast::Expr &selector_arg = *args->values[1];
    const lexer::Span span = ast::join_spans(base.span, tail.span);

    std::vector<std::unique_ptr<Node>> pos_args;
    std::vector<std::unique_ptr<Node>> kw_args;
    for (std::size_t arg_i = 2; arg_i < args->values.size(); ++arg_i) {
      const ast::Expr &arg = *args->values[arg_i];
      if (arg.kind == "AstKeywordArg" || arg.kind == "AstKeywordSpreadArg") {
        kw_args.push_back(lower_expr(arg));
      } else {
        pos_args.push_back(lower_expr(arg));
      }
    }

    bool selector_is_static = false;
    const std::string static_selector =
        static_string_literal_value(selector_arg, &selector_is_static);
    if (selector_is_static) {
      auto node = make_node("HSend", span);
      node->node_field("receiver", lower_expr(receiver_arg));
      node->string_field("selector", static_selector);
      node->list_field("pos_args", std::move(pos_args));
      node->list_field("kw_args", std::move(kw_args));
      if (block) {
        node->node_field("block", std::move(block));
      }
      return finish_iterator_send(std::move(node));
    }

    auto node = make_node("HSendDyn", span);
    node->node_field("receiver", lower_expr(receiver_arg));
    node->node_field("selector_expr", lower_expr(selector_arg));
    node->list_field("pos_args", std::move(pos_args));
    node->list_field("kw_args", std::move(kw_args));
    if (block) {
      node->node_field("block", std::move(block));
    }
    return finish_iterator_send(std::move(node));
  }

  std::unique_ptr<Node> lower_kernel_watch_send(const ast::Expr &base,
                                                std::unique_ptr<Node> send) {
    if (send == nullptr || send->kind != "HSend" ||
        string_value(*send, "selector") != "watch" || base.kind != "AstName" ||
        string_value(base, "name") != "Kernel") {
      return send;
    }
    const binder::Reference *kernel_ref = find_reference(
        base.span, "Kernel", string_value(base, "syntax_context"), "name");
    if (kernel_ref != nullptr && kernel_ref->resolved) {
      return send;
    }

    const ast::ListField *kw_args = list_field(*send, "kw_args");
    const ast::ListField *pos_args = list_field(*send, "pos_args");
    if (node_field(*send, "block") != nullptr ||
        (kw_args != nullptr && !kw_args->values.empty()) ||
        pos_args == nullptr || pos_args->values.size() != 1U) {
      auto node = make_node("HWatchUnsupported", send->span);
      node->string_field("target_kind", "arity");
      return node;
    }

    const ast::Expr *raw_target = pos_args->values.front().get();
    // watch takes a binding reference, not the result of evaluating its name.
    if (raw_target->kind == "HCall" && bool_value(*raw_target, "bare_identifier"))
      raw_target = node_field_required(*raw_target, "callable");
    const ast::Expr &target = *raw_target;
    if (target.kind == "HLoadLocal") {
      auto node = make_node("HWatchLocal", send->span);
      node->string_field("slot", string_value(target, "slot"));
      return node;
    }
    if (target.kind == "HLoadCapture") {
      auto node = make_node("HWatchCapture", send->span);
      node->string_field("slot", string_value(target, "slot"));
      return node;
    }
    if (target.kind == "HLoadIvar") {
      auto node = make_node("HWatchIvar", send->span);
      node->string_field("name", string_value(target, "name"));
      return node;
    }

    auto node = make_node("HWatchUnsupported", send->span);
    node->string_field("target_kind", target.kind);
    return node;
  }

  void collect_call_args(const ast::Expr &tail,
                         std::vector<std::unique_ptr<Node>> *pos_args,
                         std::vector<std::unique_ptr<Node>> *kw_args,
                         std::unique_ptr<Node> *block_pass = nullptr) {
    const ast::ListField *args = list_field(tail, "args");
    if (args == nullptr) {
      return;
    }
    for (const std::unique_ptr<ast::Expr> &arg : args->values) {
      if (arg->kind == "AstBlockPass") {
        // RFC block-parameters §6: route a trailing `&name` into the call's
        // block channel. The referenced local already holds a callable.
        if (block_pass != nullptr) {
          if (const ast::Expr *value = node_field(*arg, "value")) {
            *block_pass = value->kind == "AstName"
                ? lower_name(*value, "name") : lower_expr(*value);
          }
        }
      } else if (arg->kind == "AstKeywordArg" ||
                 arg->kind == "AstKeywordSpreadArg") {
        kw_args->push_back(lower_expr(*arg));
      } else {
        pos_args->push_back(lower_expr(*arg));
      }
    }
  }

  bool
  append_multiblock_keyword_args(const ast::Expr &tail,
                                 std::vector<std::unique_ptr<Node>> *kw_args) {
    const ast::Expr *suffix = node_field(tail, "suffix");
    const ast::ListField *entries =
        suffix == nullptr ? nullptr : list_field(*suffix, "entries");
    if (entries == nullptr) {
      return false;
    }
    for (const std::unique_ptr<ast::Expr> &entry : entries->values) {
      auto keyword = make_node("HKeywordArg", entry->span);
      keyword->string_field("name", string_value(*entry, "name"));
      keyword->bool_field("source_multiblock", true);
      keyword->node_field("value", lower_block(*entry));
      kw_args->push_back(std::move(keyword));
    }
    return true;
  }

  std::unique_ptr<Node> lower_block_suffix(const ast::Expr &tail) {
    const ast::Expr *block = node_field(tail, "block");
    if (block == nullptr) {
      return make_node("HUnsupported", tail.span);
    }
    return lower_block(*block);
  }

  std::unique_ptr<Node> lower_block(const ast::Expr &expr) {
    const int scope_index =
        find_next_scope_index("block", expr.span, "block_suffix");
    auto node = make_node("HClosure", expr.span);
    const binder::Signature *signature = nullptr;
    std::unique_ptr<Node> signature_node;
    if (scope_index >= 0) {
      capture_bindings_for_scope(scope_index);
      const std::vector<CapturePlan> capture_plans =
          build_capture_plans(scope_index);
      signature_node = build_block_signature(expr, scope_index);
      std::vector<std::unique_ptr<Node>> param_patterns;
      std::vector<const ast::Expr *> body_items;
      if (const ast::Expr *body_expr = node_field(expr, "body")) {
        auto wrapper = make_node("AstExprStmt", body_expr->span);
        wrapper->node_field("expr", clone_node(*body_expr));
        synthetic_items_.push_back(std::move(wrapper));
        body_items.push_back(synthetic_items_.back().get());
      } else if (const ast::ListField *body_list = list_field(expr, "body")) {
        for (const std::unique_ptr<ast::Expr> &item : body_list->values) {
          body_items.push_back(item.get());
        }
      }
      const std::string procedure_id = lower_procedure(
          scope_index, "__block__", "closure", "__block__", signature,
          body_items, expr.span, capture_plans, signature_node.get(), nullptr,
          nullptr, !bool_value(expr, "lambda_literal"), &expr);
      node->string_field("procedure", procedure_id);
      for (Procedure &procedure : procedures_) {
        if (procedure.id == procedure_id) {
          procedure.needs_nonlocal_return_target =
              procedure.nonlocal_return_block &&
              contains_nonlocal_return_for_block(expr);
          param_patterns = clone_node_list(procedure.param_patterns);
          break;
        }
      }
      if (signature_node) {
        node->node_field("signature", std::move(signature_node));
      }
      node->list_field("param_patterns", std::move(param_patterns));
      node->list_field("captures", build_capture_nodes(capture_plans));
      return node;
    }
    node->list_field("param_patterns", {});
    node->list_field("captures", {});
    return node;
  }

  std::vector<std::unique_ptr<Node>>
  build_capture_nodes(const std::vector<CapturePlan> &capture_plans) {
    std::vector<std::unique_ptr<Node>> nodes;
    for (const CapturePlan &capture : capture_plans) {
      if (capture.binding == nullptr) {
        continue;
      }
      auto node = make_node("HCapture", capture.binding->span);
      node->string_field("slot", capture.slot);
      node->string_field("name", capture.binding->name);
      node->string_field("source_kind", capture.source_kind);
      node->string_field("source_slot", capture.source_slot);
      node->string_field("source_name", capture.binding->name);
      nodes.push_back(std::move(node));
    }
    return nodes;
  }

  std::vector<std::unique_ptr<Node>>
  build_block_param_patterns(const ast::Expr &expr) {
    std::vector<std::unique_ptr<Node>> nodes;
    const ast::ListField *ast_params = list_field(expr, "params");
    if (ast_params == nullptr) {
      return nodes;
    }
    for (std::size_t index = 0; index < ast_params->values.size(); ++index) {
      const ast::Expr &param = *ast_params->values[index];
      std::unique_ptr<Node> pattern_node = pattern::parse_pattern_text(
          string_value(param, "pattern"), param.span);
      std::unique_ptr<Node> compiled_pattern =
          pattern::compile_pattern_ir(*pattern_node);
      attach_pattern_matcher_exprs(compiled_pattern.get());
      auto node = make_node("HParamPattern", param.span);
      std::string param_slot = "__arg" + std::to_string(index);
      if (pattern_node != nullptr && pattern_node->kind == "PatBind") {
        param_slot = string_value(*pattern_node, "name");
      }
      node->string_field("param_slot", param_slot);
      node->node_field("pattern", std::move(pattern_node));
      node->node_field("compiled_pattern", std::move(compiled_pattern));
      nodes.push_back(std::move(node));
    }
    return nodes;
  }

  std::unique_ptr<Node> build_block_signature(const ast::Expr &expr,
                                              int scope_index) {
    auto signature = make_node("HSignature", expr.span);
    std::vector<std::unique_ptr<Node>> params;
    const binder::Scope &scope = graph_.scopes[scope_index];
    const ast::ListField *ast_params = list_field(expr, "params");
    if (ast_params != nullptr && !ast_params->values.empty()) {
      for (std::size_t index = 0; index < ast_params->values.size(); ++index) {
        const ast::Expr &param_pattern = *ast_params->values[index];
        std::unique_ptr<Node> parsed_pattern = pattern::parse_pattern_text(
            string_value(param_pattern, "pattern"), param_pattern.span);
        std::string local_name = "__arg" + std::to_string(index);
        if (parsed_pattern != nullptr && parsed_pattern->kind == "PatBind") {
          local_name = string_value(*parsed_pattern, "name");
        }
        auto param = make_node("HParam", param_pattern.span);
        param->string_field("external_name", local_name);
        param->string_field("local_name", local_name);
        const std::string param_kind =
            string_value(param_pattern, "param_kind");
        param->string_field("kind",
                            param_kind.empty() ? "positional" : param_kind);
        param->string_field("auto_assign_kind", "none");
        param->string_field("auto_assign_target", "");
        param->string_field("type_expr", "");
        param->bool_field("has_default", false);
        param->string_field("default_kind", "");
        params.push_back(std::move(param));
      }
    } else {
      std::vector<const binder::Binding *> placeholders;
      for (const std::string &binding_id : scope.bindings) {
        const binder::Binding *binding = binding_for_id(binding_id);
        if (binding == nullptr || binding->kind != "placeholder") {
          continue;
        }
        placeholders.push_back(binding);
      }
      std::sort(placeholders.begin(), placeholders.end(),
                [](const binder::Binding *left, const binder::Binding *right) {
                  const std::string_view left_index(left->name.data() + 1,
                                                    left->name.size() - 1);
                  const std::string_view right_index(right->name.data() + 1,
                                                     right->name.size() - 1);
                  if (left_index.size() != right_index.size()) {
                    return left_index.size() < right_index.size();
                  }
                  return left_index < right_index;
                });
      for (const binder::Binding *binding : placeholders) {
        auto param = make_node("HParam", binding->span);
        param->string_field("external_name", binding->name);
        param->string_field("local_name", binding->name);
        param->string_field("kind", "positional");
        param->string_field("auto_assign_kind", "none");
        param->string_field("auto_assign_target", "");
        param->string_field("type_expr", "");
        param->bool_field("has_default", false);
        param->string_field("default_kind", "");
        params.push_back(std::move(param));
      }
    }
    signature->list_field("params", std::move(params));
    return signature;
  }

  const binder::Binding *binding_for_id(const std::string &id) const {
    const auto found = bindings_by_id_.find(id);
    return found == bindings_by_id_.end() ? nullptr : found->second;
  }

  const binder::Reference *find_reference(const lexer::Span &span,
                                          const std::string &name,
                                          const std::string &context,
                                          const std::string &ref_kind) const {
    if (current_proc_ != nullptr) {
      const auto found = refs_by_key_.find(
          RefKey{current_proc_->scope_index, span.start.offset, span.end.offset,
                 name, context, ref_kind, span.file});
      if (found != refs_by_key_.end()) {
        return found->second;
      }
    }
    const auto found = refs_by_key_.find(RefKey{
        -1, span.start.offset, span.end.offset, name, context, ref_kind, span.file});
    return found == refs_by_key_.end() ? nullptr : found->second;
  }

  std::string slot_for_binding(const std::string &binding_id) const {
    if (current_proc_ == nullptr) {
      return "";
    }
    const auto found = current_proc_->slot_by_binding_id.find(binding_id);
    return found == current_proc_->slot_by_binding_id.end() ? ""
                                                            : found->second;
  }

  std::string capture_slot_for_binding(const std::string &binding_id) const {
    if (current_proc_ == nullptr) {
      return "";
    }
    const auto found =
        current_proc_->capture_slot_by_binding_id.find(binding_id);
    return found == current_proc_->capture_slot_by_binding_id.end()
               ? ""
               : found->second;
  }

  std::string
  procedure_slot_for_name(const std::map<std::string, std::string> &slots,
                          const std::string &name,
                          const std::string &context) const {
    std::string match;
    for (const auto &[binding_id, slot] : slots) {
      const binder::Binding *binding = binding_for_id(binding_id);
      if (binding == nullptr || binding->name != name ||
          binding->context != context) {
        continue;
      }
      if (!match.empty()) {
        return "";
      }
      match = slot;
    }
    return match;
  }

  std::unique_ptr<Node>
  lower_procedure_name_fallback(const ast::Expr &expr, const std::string &name,
                                const std::string &context) const {
    if (current_proc_ == nullptr) {
      return nullptr;
    }
    const std::string local_slot = procedure_slot_for_name(
        current_proc_->slot_by_binding_id, name, context);
    if (!local_slot.empty()) {
      auto node = make_node("HLoadLocal", expr.span);
      node->string_field("slot", local_slot);
      return node;
    }
    const std::string capture_slot = procedure_slot_for_name(
        current_proc_->capture_slot_by_binding_id, name, context);
    if (!capture_slot.empty()) {
      auto node = make_node("HLoadCapture", expr.span);
      node->string_field("slot", capture_slot);
      return node;
    }
    return nullptr;
  }

  static std::string last_path_segment(const std::string &path) {
    const std::size_t dot = path.rfind('.');
    if (dot == std::string::npos) {
      return path;
    }
    return path.substr(dot + 1);
  }

  bool notebook_module_import(const binder::Binding &binding) const {
    return notebook_options_ && notebook_options_->import_paths && binding.kind == "import_alias" &&
        binding.role == "module_import" && notebook_options_->import_paths->count(binding.source);
  }

  const binder::Binding *notebook_namespace_binding(const ast::Expr &base) const {
    if (base.kind != "AstName") return nullptr;
    const auto *ref = find_reference(base.span, string_value(base, "name"), string_value(base, "syntax_context"), "name");
    const auto *binding = ref && ref->resolved ? binding_for_id(ref->binding_id) : nullptr;
    return binding && notebook_module_import(*binding) ? binding : nullptr;
  }

  std::string notebook_export_path(const std::string &module, const std::string &name) const {
    if (!notebook_options_ || !notebook_options_->import_paths) return {};
    const auto found = notebook_options_->import_paths->find(module);
    if (found == notebook_options_->import_paths->end()) return {};
    const auto value = found->second.find(name);
    if (value != found->second.end()) return value->second;
    binder::Binding binding;
    binding.role = "from_import";
    binding.source = module + ":" + name;
    return stdlib_import_alias_constant_path(binding);
  }

  std::string import_alias_constant_path(const binder::Binding &binding) const {
    if (binding.role == "from_import") {
      const auto colon = binding.source.rfind(':');
      if (colon != std::string::npos) {
        const auto path = notebook_export_path(binding.source.substr(0, colon), binding.source.substr(colon + 1));
        if (!path.empty()) return path;
      }
    }
    return stdlib_import_alias_constant_path(binding);
  }

  static std::string
  stdlib_import_alias_constant_path(const binder::Binding &binding) {
    if (binding.role == "module_import" && binding.source == "task") {
      return "task";
    }
    if (binding.role == "module_import" && binding.source == "task.flow") {
      return "task.flow";
    }
    // The `io` and `net` stdlib namespaces resolve to native prelude constants
    // (RuntimeNativeTypeKind::Io / ::Net) that answer the nested-type selectors
    // (`io.ByteBuffer`, `net.tcp`, ...). They have no stored alias slot, so a
    // bare `import io` / `import net` reference must lower to HLoadConst rather
    // than reading an uninitialized local (verifier BC1313).
    if (binding.role == "module_import" &&
        (binding.source == "io" || binding.source == "net" ||
         binding.source == "system")) {
      return binding.source;
    }
    // `import net.http` binds `http` to the net.http namespace constant.
    if (binding.role == "module_import" && binding.source == "net.http") {
      return "net.http";
    }
    if (binding.role == "module_import" && binding.source == "net.http.json") {
      return "net.http.json";
    }
    if (binding.role == "module_import" && binding.source == "net.http.form") {
      return "net.http.form";
    }
    if (binding.role != "from_import") {
      return "";
    }
    if (binding.source == "notebook.ui:AudioCodec") {
      return "notebook.ui.AudioCodec";
    }
    if (binding.source == "notebook.ui:Stopwatch") {
      return "notebook.ui.Stopwatch";
    }
    if (binding.source == "sync:Channel") {
      return "sync.Channel";
    }
    if (binding.source == "sync:Mutex") {
      return "sync.Mutex";
    }
    if (binding.source == "sync:Atomic") {
      return "sync.Atomic";
    }
    if (binding.source == "sync:Barrier") {
      return "sync.Barrier";
    }
    if (binding.source == "task.flow:Flow") {
      return "Flow";
    }
    if (binding.source == "task.flow:ThreadedCollection") {
      return "ThreadedCollection";
    }
    // `from io import ByteBuffer` / `from net import tcp` and their siblings
    // name a nested stdlib type whose runtime constant path is `module.member`
    // (e.g. "io.ByteBuffer", "net.tcp"). These all resolve in
    // lookup_native_prelude_constant, so the alias loads via HLoadConst.
    if (binding.source == "io:ByteBuffer") {
      return "io.ByteBuffer";
    }
    if (binding.source == "io:ByteSlice") {
      return "io.ByteSlice";
    }
    if (binding.source == "io:Pipe") {
      return "io.Pipe";
    }
    if (binding.source == "io:Buffer") {
      return "io.Buffer";
    }
    if (binding.source == "io:Logger") {
      return "io.Logger";
    }
    if (binding.source == "net:tcp") {
      return "net.tcp";
    }
    if (binding.source == "net:udp") {
      return "net.udp";
    }
    if (binding.source == "net:Endpoint") {
      return "net.Endpoint";
    }
    // `from net.http import Client` / `Request` / `RequestBody` -> the
    // net.http type objects, which construct or dispatch via their native
    // selectors.
    if (binding.source == "net.http:Client") {
      return "net.http.Client";
    }
    if (binding.source == "net.http:Request") {
      return "net.http.Request";
    }
    if (binding.source == "net.http:RequestBody") {
      return "net.http.RequestBody";
    }
    if (binding.source == "net.http:Headers") {
      return "net.http.Headers";
    }
    if (binding.source == "net.http:Server") {
      return "net.http.Server";
    }
    if (binding.source == "net.http:ServerRequest") {
      return "net.http.ServerRequest";
    }
    if (binding.source == "net.http:ServerResponse") {
      return "net.http.ServerResponse";
    }
    if (binding.source == "net.http:json") {
      return "net.http.json";
    }
    if (binding.source == "net.http:form") {
      return "net.http.form";
    }
    if (binding.source == "net.http.json:get_json") {
      return "net.http.json.get_json";
    }
    if (binding.source == "net.http.json:post_json") {
      return "net.http.json.post_json";
    }
    if (binding.source == "net.http.form:FormBody") {
      return "net.http.form.FormBody";
    }
    return "";
  }

  static std::string map_unary_selector(const std::string &op) {
    if (op == "+") {
      return "u+";
    }
    if (op == "-") {
      return "u-";
    }
    return op;
  }

  static std::string map_loop_kind(const std::string &kind) {
    if (kind == "AstWhile") {
      return "while";
    }
    if (kind == "AstUntil") {
      return "until";
    }
    if (kind == "AstDoWhile") {
      return "do_while";
    }
    return "loop";
  }

  std::vector<std::unique_ptr<ast::Expr>> synthetic_items_;
};

} // namespace

Program lower_module(const std::vector<std::unique_ptr<ast::Expr>> &items,
                     const std::string &module_name,
                     const binder::BindGraph &bind_graph) {
  Lowerer lowerer(items, module_name, bind_graph);
  return lowerer.lower();
}

NotebookLoweringResult
lower_notebook_cell(const std::vector<std::unique_ptr<ast::Expr>> &items,
                    const std::string &module_name,
                    const binder::BindGraph &bind_graph,
                    const NotebookLoweringOptions &options) {
  Lowerer lowerer(items, module_name, bind_graph, &options);
  return lowerer.lower_notebook();
}

std::string program_to_json(const Program &program,
                            const std::string &module_name,
                            const std::string &source_hash) {
  std::ostringstream out;
  out << "{\n";
  out << "  \"format\": \"sputnik.hir.v1\",\n";
  if (module_name.empty()) {
    out << "  \"module\": null,\n";
  } else {
    out << "  \"module\": \"" << json_escape(module_name) << "\",\n";
  }
  out << "  \"root\":";
  if (program.root) {
    append_node_json(out, *program.root);
  } else {
    out << "null";
  }
  out << ",\n";
  out << "  \"procedures\": [\n";
  for (std::size_t i = 0; i < program.procedures.size(); ++i) {
    const Procedure &procedure = program.procedures[i];
    out << "    {\"id\":\"" << json_escape(procedure.id) << "\",\"name\":\""
        << json_escape(procedure.name) << "\",\"kind\":\""
        << json_escape(procedure.kind) << "\",\"owner\":\""
        << json_escape(procedure.owner) << "\",\"nonlocal_return_block\":"
        << (procedure.nonlocal_return_block ? "true" : "false")
        << ",\"needs_nonlocal_return_target\":"
        << (procedure.needs_nonlocal_return_target ? "true" : "false")
        << ",\"span\":";
    append_span_json(out, procedure.span);
    out << ",\"signature\":";
    append_node_json(out, *procedure.signature);
    out << ",\"locals\":[";
    for (std::size_t local_i = 0; local_i < procedure.locals.size();
         ++local_i) {
      if (local_i != 0) {
        out << ",";
      }
      const ProcedureLocal &local = procedure.locals[local_i];
      out << "{\"slot\":\"" << json_escape(local.slot) << "\",\"name\":\""
          << json_escape(local.name) << "\",\"role\":\""
          << json_escape(local.role) << "\",\"binding_kind\":\""
          << json_escape(local.binding_kind) << "\",\"span\":";
      append_span_json(out, local.span);
      out << "}";
    }
    out << "],\"captures\":[";
    for (std::size_t capture_i = 0; capture_i < procedure.captures.size();
         ++capture_i) {
      if (capture_i != 0) {
        out << ",";
      }
      const ProcedureCapture &capture = procedure.captures[capture_i];
      out << "{\"slot\":\"" << json_escape(capture.slot) << "\",\"name\":\""
          << json_escape(capture.name) << "\",\"source_kind\":\""
          << json_escape(capture.source_kind) << "\",\"source_slot\":\""
          << json_escape(capture.source_slot) << "\",\"source_name\":\""
          << json_escape(capture.source_name) << "\",\"span\":";
      append_span_json(out, capture.span);
      out << "}";
    }
    out << "],\"body\":";
    append_node_json(out, *procedure.body);
    out << "}";
    if (i + 1 < program.procedures.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ],\n";
  out << "  \"constants\": [],\n";
  out << "  \"source_hash\": \"sha256:" << source_hash << "\"\n";
  out << "}\n";
  return out.str();
}

} // namespace sputnik::hir
