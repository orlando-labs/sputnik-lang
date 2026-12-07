#pragma once

#include "bytecode/format.h"
#include <optional>

namespace sputnik::bytecode {

// Read-only expressions over one row, with integer accumulator writes staged
// until all guards pass. Every slot denotes an immutable intermediate result.
// Unknown operations or a failed guard leave the original block in charge.
struct RowBlock {
  enum Kind { Unknown, Row, Integer, String, Symbol, False };
  enum Op {
    Input,
    Capture,
    Literal,
    Column,
    Key,
    Size,
    Length,
    Decimal,
    Concat,
    Add,
    Sub,
    Mul,
    Remainder,
    RequireEqual
  };
  struct Step {
    Op op;
    Kind kind;
    int lhs = 0, rhs = 0;
    std::int64_t literal = 0;
  };
  static constexpr int max_steps = 64, max_captures = 8, max_strings = 4;
  std::vector<Step> steps;
  // Capture inputs are slots 1..N. Reassignments refer to expression slots.
  std::vector<int> outputs;
  bool map = false;
  int result = -1;
};

inline std::optional<RowBlock> row_block(const BcModule &module,
                                         const BcCode &code) {
  using R = RowBlock;
  const auto &ops = code.instructions;
  if (code.kind != CodeKind::Block || code.flags ||
      !code.handler_table.empty() || code.reg_count == 0 ||
      code.reg_count > 128 || ops.size() < 4 || ops.size() > 160 ||
      code.capture_layout.size() > R::max_captures ||
      ops[0].opcode != Opcode::PBind || ops[0].operands.size() != 2 ||
      ops[0].operands[0].value != 0 || ops[0].operands[1].value != 0 ||
      ops[1].opcode != Opcode::PCommit || ops[1].operands.size() != 2 ||
      ops[1].operands[0].value != 0 || ops[1].operands[1].value != 1)
    return std::nullopt;
  R plan;
  std::vector<int> regs(code.reg_count, -1);
  auto emit = [&](R::Step step) {
    plan.steps.push_back(step);
    return static_cast<int>(plan.steps.size() - 1);
  };
  auto require = [&](int i, R::Kind kind) {
    if (i < 0)
      return false;
    auto &actual = plan.steps[i].kind;
    if (actual == R::Unknown)
      actual = kind;
    return actual == kind;
  };
  regs[0] = emit({R::Input, R::Row});
  for (size_t i = 0; i < code.capture_layout.size(); ++i)
    plan.outputs.push_back(emit({R::Capture, R::Integer}));
  bool indexed = false;
  int strings = 0;
  for (size_t pc = 2; pc < ops.size(); ++pc) {
    auto &ins = ops[pc];
    auto op = ins.opcode;
    auto operand = [&](size_t i) -> size_t {
      return i < ins.operands.size()
                 ? static_cast<size_t>(ins.operands[i].value)
                 : SIZE_MAX;
    };
    auto reg = [&](size_t i) {
      return operand(i) < regs.size() ? regs[operand(i)] : -1;
    };
    auto dst = operand(0);
    int a = reg(1), b = reg(4), result = -1;
    if (op == Opcode::Return) {
      if (!indexed || !require(reg(0), R::Integer))
        return std::nullopt;
      plan.result = reg(0);
      for (auto &step : plan.steps)
        if (step.kind == R::Unknown)
          step.kind = R::Integer;
      return plan;
    }
    if (op == Opcode::CloseUpvalues && dst == 0)
      continue;
    if (op == Opcode::StoreUpval) {
      if (dst >= plan.outputs.size() || !require(a, R::Integer))
        return std::nullopt;
      plan.outputs[dst] = a;
      continue;
    }
    if (op == Opcode::JumpIfTrue || op == Opcode::JumpIfFalse) {
      // A != comparison speculates equality. Branches on other values
      // require ordinary truthiness and are deliberately excluded.
      if (reg(0) < 0 || plan.steps[reg(0)].kind != R::False ||
          operand(1) <= pc || operand(1) >= ops.size())
        return std::nullopt;
      if (op == Opcode::JumpIfFalse)
        pc = operand(1) - 1;
      continue;
    }
    if (dst >= regs.size())
      return std::nullopt;
    if (op == Opcode::Move)
      result = a;
    else if (op == Opcode::LoadUpval && operand(1) < plan.outputs.size())
      result = plan.outputs[operand(1)];
    else if (op == Opcode::LoadK && operand(1) < module.const_pool.size()) {
      auto &k = module.const_pool[operand(1)];
      if (k.kind == ConstantKind::Integer)
        result = emit({R::Literal, R::Integer, 0, 0, k.int_value});
      if (k.kind == ConstantKind::StringRef && k.ref_id < module.strings.size())
        result = emit({R::Literal, R::String, 0, 0, k.ref_id});
      if (k.kind == ConstantKind::SymbolRef && k.ref_id < module.symbols.size())
        result = emit({R::Literal, R::Symbol, 0, 0, k.ref_id});
    } else if (op == Opcode::Send || op == Opcode::Call) {
      const auto first = op == Opcode::Send ? 4U : 3U;
      const auto count = operand(first - 1);
      if (count > 1 || ins.operands.size() != first + count + 3 ||
          operand(first + count) != 0 ||
          (operand(first + count + 1) != UINT32_MAX &&
           operand(first + count + 1) != SIZE_MAX) ||
          operand(first + count + 2) >= code.call_site_table.size() || a < 0)
        return std::nullopt;
      const auto &site = code.call_site_table[operand(first + count + 2)];
      if (site.pc != pc || site.slot != operand(first + count + 2))
        return std::nullopt;
      if (op == Opcode::Call) {
        if (count || site.flags != kCallSiteFlagBareIdentifier)
          return std::nullopt;
        result = a;
      } else {
        if (operand(2) >= module.symbols.size() ||
            (site.flags &&
             (count || site.flags != kCallSiteFlagPropertyAccess)))
          return std::nullopt;
        const auto &name = module.symbols[operand(2)];
        if (!count && name == "length") {
          if (a == 0)
            result = emit({R::Size, R::Integer});
          else if (require(a, R::String))
            result = emit({R::Length, R::Integer, a});
        } else if (!count && name == "to_str" && require(a, R::Integer)) {
          result = emit({R::Decimal, R::String, a, 0, strings++});
        } else if (count == 1 && b >= 0) {
          if (name == "[]" && a == 0 && plan.steps[b].op == R::Literal) {
            const auto key = plan.steps[b];
            if (key.kind != R::Symbol &&
                (key.kind != R::Integer || key.literal < 0))
              return std::nullopt;
            const bool map = key.kind == R::Symbol;
            if (indexed && plan.map != map)
              return std::nullopt;
            plan.map = map;
            indexed = true;
            const auto lookup = map ? R::Key : R::Column;
            for (size_t i = 1; i < plan.steps.size(); ++i)
              if (plan.steps[i].op == lookup &&
                  plan.steps[i].literal == key.literal)
                result = static_cast<int>(i);
            if (result < 0)
              result = emit({lookup, R::Unknown, 0, 0, key.literal});
          } else {
            const auto kind = plan.steps[a].kind == R::String ||
                                      plan.steps[b].kind == R::String
                                  ? R::String
                                  : R::Integer;
            if (!require(a, kind) || !require(b, kind))
              return std::nullopt;
            if (name == "!=")
              result = emit({R::RequireEqual, R::False, a, b});
            else if (kind == R::String && name == "+")
              result = emit({R::Concat, R::String, a, b, strings++});
            else if (kind == R::Integer) {
              if (name == "+")
                result = emit({R::Add, kind, a, b});
              if (name == "-")
                result = emit({R::Sub, kind, a, b});
              if (name == "*")
                result = emit({R::Mul, kind, a, b});
              if (name == "%")
                result = emit({R::Remainder, kind, a, b});
            }
          }
        }
      }
    }
    if (result < 0 || plan.steps.size() > R::max_steps ||
        strings > R::max_strings)
      return std::nullopt;
    regs[dst] = result;
  }
  return std::nullopt;
}

} // namespace sputnik::bytecode
