#pragma once
#include "bytecode/format.h"
#include <array>
#include <optional>
namespace sputnik::bytecode {
struct ValidatedHandleConstructor {
  std::uint32_t function_constant = 0, field_symbol = 0, field_site = 0, store_pc = 0;
};
// Recognize only the successful straight-line branch of:
// value = data; @field = native_existing_handle(value) or <arbitrary fallback>.
// Nothing about a class/function name is assumed. The host must additionally
// resolve the live native function and check its EXISTING_HANDLE leaf contract.
inline std::optional<ValidatedHandleConstructor> validated_handle_constructor(const BcModule &module, const BcCode &code) {
  if (code.kind != CodeKind::Method || code.flags != 0 || !code.handler_table.empty() ||
      !code.capture_layout.empty() || code.reg_count > 64 || code.instructions.size() < 11) return {};
  const auto &ins = code.instructions;
  enum Value { Unknown, Input, Self, Function, Checked };
  std::array<Value, 64> values{}; values[0] = Input;
  const auto reg = [&](int64_t id) { return id >= 0 && id < code.reg_count; };
  const auto absent = [](int64_t id) { return id == -1 || id == UINT32_MAX; };
  const auto call = [&](const Instruction &i, int args, std::uint32_t flags) {
    const auto &o = i.operands;
    if (i.opcode != Opcode::Call || o.size() != static_cast<size_t>(6 + args) ||
        !reg(o[0].value) || !reg(o[1].value) || o[2].value != args ||
        o[3 + args].value != 0 || !absent(o[4 + args].value) || o[5 + args].value < 0 ||
        static_cast<size_t>(o[5 + args].value) >= code.call_site_table.size()) return false;
    return code.call_site_table[o[5 + args].value].flags == flags;
  };
  const auto &a = ins[0].operands;
  if (!call(ins[0], 0, kCallSiteFlagBareIdentifier) || values[a[1].value] != Input) return {};
  values[a[0].value] = Input;
  const auto &b = ins[1].operands;
  if (ins[1].opcode != Opcode::Move || b.size() != 2 || !reg(b[0].value) || !reg(b[1].value) || values[b[1].value] != Input) return {};
  values[b[0].value] = Input;
  const auto &c = ins[2].operands;
  if (ins[2].opcode != Opcode::LoadSelf || c.size() != 1 || !reg(c[0].value)) return {};
  values[c[0].value] = Self;
  const auto &d = ins[3].operands;
  if (ins[3].opcode != Opcode::LookupConst || d.size() != 2 || !reg(d[0].value) ||
      d[1].value < 0 || static_cast<size_t>(d[1].value) >= module.const_pool.size() ||
      module.const_pool[d[1].value].kind != ConstantKind::Path) return {};
  values[d[0].value] = Function;
  const auto &e = ins[4].operands;
  if (!call(ins[4], 1, 0) || values[e[1].value] != Function || !reg(e[3].value) || values[e[3].value] != Input) return {};
  values[e[0].value] = Checked;
  const auto &f = ins[5].operands;
  if (ins[5].opcode != Opcode::Move || f.size() != 2 || !reg(f[0].value) || !reg(f[1].value) || values[f[1].value] != Checked) return {};
  values[f[0].value] = Checked;
  const auto &g = ins[6].operands;
  if (ins[6].opcode != Opcode::JumpIfTrue || g.size() != 2 || !reg(g[0].value) || values[g[0].value] != Checked ||
      g[1].value != static_cast<int64_t>(ins.size() - 3)) return {};
  const auto &store = ins[ins.size() - 3]; const auto &s = store.operands;
  if (store.opcode != Opcode::StoreIvar || s.size() != 4 || !reg(s[0].value) || values[s[0].value] != Self ||
      !reg(s[2].value) || values[s[2].value] != Checked || s[1].value < 0 || s[3].value < 0 ||
      static_cast<size_t>(s[1].value) >= module.symbols.size() || static_cast<size_t>(s[3].value) >= code.ivar_site_table.size()) return {};
  const auto &close = ins[ins.size() - 2]; const auto &ret = ins.back();
  if (close.opcode != Opcode::CloseUpvalues || close.operands.size() != 1 || close.operands[0].value != 0 ||
      ret.opcode != Opcode::Return || ret.operands.size() != 1 || !reg(ret.operands[0].value) ||
      values[ret.operands[0].value] != Checked) return {};
  return ValidatedHandleConstructor{static_cast<uint32_t>(d[1].value), static_cast<uint32_t>(s[1].value),
    static_cast<uint32_t>(s[3].value), static_cast<uint32_t>(ins.size() - 3)};
}
}
