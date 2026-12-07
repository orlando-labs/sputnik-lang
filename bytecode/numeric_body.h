#pragma once

#include "bytecode/format.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace sputnik::bytecode {

// A speculative, read-only path. Both backends guard arguments, list elements
// and lexical callees. Any miss restarts the original body, including its
// dispatch, overflow policy, fault locations and bare-identifier calls.
struct NumericBody {
  enum Kind { Unknown, Int, List };
  enum Op { Copy, Count, Index, Add, Sub, Mul, Div, Jump, JumpLe, JumpGe };
  struct Step {
    Op op;
    int dst, lhs, rhs;
  };
  struct Guard {
    int parent, slot;
    std::uint32_t code_id;
  };
  static constexpr int max_slots = 192, max_guards = 16;
  int argc = 0, result = -1;
  std::vector<Kind> kinds;
  std::vector<std::pair<int, std::int64_t>> constants;
  std::vector<Guard> guards;
  std::vector<Step> steps;
};

namespace detail {
class NumericBodyBuilder {
  using B = NumericBody;
  const BcModule &module;
  B body;
  int budget = 256;
  // Copy edges must agree on the representation of both slots.
  std::vector<int> parents;

  int root(int i) {
    while (i != parents[i])
      i = parents[i];
    return i;
  }

  int fresh(B::Kind kind = B::Unknown) {
    int i = static_cast<int>(parents.size());
    parents.push_back(i);
    body.kinds.push_back(kind);
    return i;
  }

  bool require(int i, B::Kind k) {
    if (i < 0)
      return false;
    auto &kind = body.kinds[root(i)];
    if (kind == B::Unknown)
      kind = k;
    return k == B::Unknown || k == kind;
  }

  bool copy(int dst, int src) {
    if (src < 0 || !require(dst, body.kinds[root(src)]))
      return false;
    parents[root(src)] = root(dst);
    if (dst != src)
      body.steps.push_back({B::Copy, dst, src, 0});
    return true;
  }

  int constant(int id) {
    if (id < 0 || static_cast<size_t>(id) >= module.const_pool.size() ||
        module.const_pool[id].kind != ConstantKind::Integer)
      return -1;
    auto value = module.const_pool[id].int_value;
    for (auto c : body.constants)
      if (c.second == value)
        return c.first;
    int i = fresh(B::Int);
    body.constants.emplace_back(i, value);
    return i;
  }

  // A name only predicts a target. Execution must verify the live code id.
  int capture(const BcCode &code, int parent, int slot) {
    for (size_t i = 0; i < body.guards.size(); ++i) {
      const auto &g = body.guards[i];
      if (g.parent == parent && g.slot == slot)
        return static_cast<int>(i);
    }
    if (slot < 0 || static_cast<size_t>(slot) >= code.capture_layout.size() ||
        body.guards.size() >= B::max_guards)
      return -1;
    const auto &entry = code.capture_layout[slot];
    if (entry.slot != static_cast<unsigned>(slot) ||
        entry.source_name_str_id >= module.strings.size())
      return -1;
    const auto &name = module.strings[entry.source_name_str_id];
    for (const auto &m : module.methods) {
      if (m.owner_dispatch_ref == 0 &&
          m.selector_sym_id < module.symbols.size() &&
          module.symbols[m.selector_sym_id] == name) {
        body.guards.push_back({parent, slot, m.entry_code_id});
        return static_cast<int>(body.guards.size()) - 1;
      }
    }
    return -1;
  }

  int lower(const BcCode &code, int env, const std::vector<int> &args,
            int depth) {
    if (depth > 5 || code.kind != CodeKind::Method || code.flags ||
        !code.handler_table.empty() || code.reg_count > 64 ||
        code.local_layout.size() > code.reg_count ||
        code.instructions.empty() || code.instructions.size() > 80 ||
        code.instructions.back().opcode != Opcode::Return)
      return -1;
    int n = static_cast<int>(code.instructions.size());
    if ((budget -= n) < 0)
      return -1;
    auto m = std::find_if(
        module.methods.begin(), module.methods.end(),
        [&](const BcMethod &m) { return m.entry_code_id == code.code_id; });
    if (m == module.methods.end() || m->owner_dispatch_ref || m->flags ||
        m->params.size() > 8 || m->params.size() > code.local_layout.size() ||
        !m->default_thunk_ids.empty() || !m->type_hook_ids.empty() ||
        !m->clause_table.empty() || !m->auto_assign_desc.empty())
      return -1;
    for (const auto &p : m->params)
      if (p.flags)
        return -1;
    const int argc = static_cast<int>(m->params.size());
    if (depth && args.size() != m->params.size())
      return -1;
    if (!depth)
      body.argc = argc;
    const int locals = static_cast<int>(code.local_layout.size());
    std::vector<int> regs(code.reg_count, -1), labels(n, -1);
    std::vector<std::uint64_t> incoming(n, UINT64_MAX);
    std::vector<std::pair<int, int>> fixups;
    auto operand = [](const Instruction &ins, size_t i) -> int {
      if (i >= ins.operands.size())
        return -1;
      auto v = ins.operands[i].value;
      return v >= 0 && v <= std::numeric_limits<int>::max()
                 ? static_cast<int>(v)
                 : -1;
    };
    std::uint64_t defined = (1ULL << argc) - 1, written = 0;
    for (const auto &ins : code.instructions) {
      if (ins.opcode == Opcode::Jump || ins.opcode == Opcode::JumpIfFalse) {
        int target = operand(ins, ins.opcode == Opcode::Jump ? 0 : 1);
        if (target < 0 || target >= n)
          return -1;
        labels[target] = 0;
      } else if (ins.opcode != Opcode::CloseUpvalues &&
                 ins.opcode != Opcode::Return) {
        int d = operand(ins, 0);
        if (d >= 0 && d < argc)
          written |= 1ULL << d;
      }
    }
    for (int i = 0; i < locals; ++i) {
      const auto &local = code.local_layout[i];
      if (local.slot != static_cast<unsigned>(i) ||
          local.binding_kind_str_id >= module.strings.size() ||
          module.strings[local.binding_kind_str_id] != "local")
        return -1;
      if (depth && i < argc) {
        if (args[i] < 0)
          return -1;
        regs[i] = args[i];
        if (written & (1ULL << i)) {
          regs[i] = fresh();
          if (!copy(regs[i], args[i]))
            return -1;
        }
      } else
        regs[i] = fresh();
    }
    auto read = [&](int i) {
      if (i < 0 || static_cast<size_t>(i) >= regs.size() ||
          (i < locals && !(defined & (1ULL << i))))
        return -1;
      return regs[i];
    };
    for (int pc = 0; pc < n; ++pc) {
      // Only initialized locals survive a control-flow join. Temporary
      // aliases (including bare reads) cannot outlive a write to their source.
      if (labels[pc] >= 0) {
        labels[pc] = static_cast<int>(body.steps.size());
        defined &= incoming[pc];
        incoming[pc] = defined;
        std::fill(regs.begin() + locals, regs.end(), -1);
      }
      auto branch = [&](B::Op op, int target, int a, int b) {
        if (target <= pc && (incoming[target] & ~defined))
          return false;
        incoming[target] &= defined;
        fixups.emplace_back(static_cast<int>(body.steps.size()), target);
        body.steps.push_back({op, 0, a, b});
        return true;
      };
      const auto &ins = code.instructions[pc];
      auto arg = [&](size_t i) { return operand(ins, i); };
      auto op = ins.opcode;
      int d = arg(0), a = read(arg(1)), b = -1, src = -1;
      if (op == Opcode::Safepoint)
        continue;
      if (op == Opcode::CloseUpvalues && pc == n - 2 && d == 0)
        continue;
      if (op == Opcode::Jump) {
        if (!branch(B::Jump, d, 0, 0))
          return -1;
        defined = UINT64_MAX;
        continue;
      }
      if (d < 0 || static_cast<size_t>(d) >= regs.size())
        return -1;
      if (op == Opcode::Return) {
        if (pc != n - 1)
          return -1;
        for (auto f : fixups)
          body.steps[f.first].dst = labels[f.second];
        return read(d);
      }
      B::Op action = B::Copy;
      if (op == Opcode::LoadUpval) {
        int guard = capture(code, env, arg(1));
        if (guard < 0 || d < locals)
          return -1;
        regs[d] = -2 - guard; // Only an explicit CALL can consume this slot.
        continue;
      } else if (op == Opcode::Move)
        src = a;
      else if (op == Opcode::LoadK)
        src = constant(arg(1));
      else if (op == Opcode::Call || op == Opcode::Send) {
        int first = op == Opcode::Send ? 4 : 3, count = arg(first - 1);
        if (count < 0 || count > 8 ||
            ins.operands.size() != size_t(first + count + 3) ||
            arg(first + count) != 0)
          return -1;
        auto block = ins.operands[first + count + 1].value;
        if (block != -1 && block != UINT32_MAX)
          return -1;
        int site = arg(first + count + 2);
        if (site < 0 || size_t(site) >= code.call_site_table.size())
          return -1;
        auto &entry = code.call_site_table[site];
        if (entry.pc != unsigned(pc) || entry.slot != unsigned(site))
          return -1;
        if (op == Opcode::Call && !count &&
            entry.flags == kCallSiteFlagBareIdentifier)
          src = a;
        else if (entry.flags)
          return -1;
        else if (op == Opcode::Call) {
          if (a > -2)
            return -1;
          int child = -2 - a;
          auto id = body.guards[child].code_id;
          auto callee = std::find_if(
              module.code_objects.begin(), module.code_objects.end(),
              [&](const BcCode &c) { return c.code_id == id; });
          if (callee == module.code_objects.end())
            return -1;
          std::vector<int> inputs;
          for (int j = 0; j < count; ++j)
            inputs.push_back(read(arg(first + j)));
          src = lower(*callee, child, inputs, depth + 1);
        } else {
          if (arg(2) < 0 || size_t(arg(2)) >= module.symbols.size())
            return -1;
          auto &sel = module.symbols[arg(2)];
          if (!count && sel == "count")
            action = B::Count;
          else {
            if (count != 1)
              return -1;
            b = read(arg(first));
            if (sel == "[]")
              action = B::Index;
            else if (sel == "+")
              action = B::Add;
            else if (sel == "-")
              action = B::Sub;
            else if (sel == "*")
              action = B::Mul;
            else if (sel == "/")
              action = B::Div;
            else if (sel == ">")
              action = B::JumpLe;
            else if (sel == "<")
              action = B::JumpGe;
            else
              return -1;
          }
        }
      } else {
        switch (op) {
        case Opcode::IAdd:
        case Opcode::IAddK:
          action = B::Add;
          break;
        case Opcode::ISub:
        case Opcode::ISubK:
          action = B::Sub;
          break;
        case Opcode::IMul:
        case Opcode::IMulK:
          action = B::Mul;
          break;
        case Opcode::IGt:
        case Opcode::IGtK:
          action = B::JumpLe;
          break;
        case Opcode::ILt:
        case Opcode::ILtK:
          action = B::JumpGe;
          break;
        default:
          return -1;
        }
        b = op == Opcode::IAddK || op == Opcode::ISubK || op == Opcode::IMulK ||
                    op == Opcode::IGtK || op == Opcode::ILtK
                ? constant(arg(2))
                : read(arg(2));
      }
      if (action != B::Copy) {
        if (!require(a, action == B::Count || action == B::Index ? B::List
                                                                 : B::Int) ||
            (action != B::Count && !require(b, B::Int)))
          return -1;
        if (action == B::JumpLe || action == B::JumpGe) {
          if (d < locals || pc + 1 >= n || labels[pc + 1] >= 0)
            return -1;
          const auto &jump = code.instructions[++pc];
          if (jump.opcode != Opcode::JumpIfFalse || operand(jump, 0) != d ||
              !branch(action, operand(jump, 1), a, b))
            return -1;
          regs[d] = -1;
          continue;
        }
        src = d < locals ? regs[d] : fresh();
        if (action != B::Index && !require(src, B::Int))
          return -1;
        body.steps.push_back({action, src, a, action == B::Count ? 0 : b});
      }
      if (src < 0)
        return -1;
      if (d >= locals)
        regs[d] = src;
      else {
        if (src != regs[d] && !copy(regs[d], src))
          return -1;
        std::replace(regs.begin() + locals, regs.end(), regs[d], -1);
        defined |= 1ULL << d;
      }
    }
    return -1;
  }

public:
  explicit NumericBodyBuilder(const BcModule &m) : module(m) {}
  std::optional<B> build(const BcCode &code) {
    body.result = lower(code, -1, {}, 0);
    if (!require(body.result, B::Int) || body.steps.empty() ||
        body.kinds.size() > B::max_slots)
      return std::nullopt;
    for (size_t i = 0; i < body.kinds.size(); ++i)
      body.kinds[i] =
          body.kinds[root(static_cast<int>(i))] == B::List ? B::List : B::Int;
    return std::move(body);
  }
};
} // namespace detail

inline std::optional<NumericBody> numeric_body(const BcModule &module,
                                               const BcCode &code) {
  return detail::NumericBodyBuilder(module).build(code);
}

} // namespace sputnik::bytecode
