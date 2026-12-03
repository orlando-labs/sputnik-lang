#include "runtime/value.h"
#include "runtime/objects.h"

#include "frontend/ast/expr.h"

#include <atomic>
#include <utility>
#include <variant>

namespace sputnik::runtime {

std::string runtime_ast_node_kind(const RuntimeAstNode &node) {
  return node.node != nullptr ? node.node->kind : std::string{};
}

std::string runtime_ast_node_source(const RuntimeAstNode &node) {
  if (node.node == nullptr || node.source == nullptr) {
    return {};
  }
  const std::size_t begin = node.node->span.start.offset;
  const std::size_t end = node.node->span.end.offset;
  if (begin > end || end > node.source->size()) {
    return {};
  }
  return node.source->substr(begin, end - begin);
}

const char *native_type_name(RuntimeNativeTypeKind kind) {
  switch (kind) {
  case RuntimeNativeTypeKind::TaskModule:
    return "TaskModule";
  case RuntimeNativeTypeKind::TaskLocal:
    return "TaskLocal";
  case RuntimeNativeTypeKind::Channel:
    return "Channel";
  case RuntimeNativeTypeKind::Mutex:
    return "Mutex";
  case RuntimeNativeTypeKind::Atomic:
    return "Atomic";
  case RuntimeNativeTypeKind::Barrier:
    return "Barrier";
  case RuntimeNativeTypeKind::Flow:
    return "Flow";
  case RuntimeNativeTypeKind::ThreadedCollection:
    return "ThreadedCollection";
  case RuntimeNativeTypeKind::Kernel:
    return "Kernel";
  case RuntimeNativeTypeKind::Math:
    return "Math";
  case RuntimeNativeTypeKind::Json:
    return "Json";
  case RuntimeNativeTypeKind::Yaml:
    return "Yaml";
  case RuntimeNativeTypeKind::System:
    return "system";
  case RuntimeNativeTypeKind::Base64:
    return "Base64";
  case RuntimeNativeTypeKind::Base64Url:
    return "Base64Url";
  case RuntimeNativeTypeKind::Hex:
    return "Hex";
  case RuntimeNativeTypeKind::Digest:
    return "Digest";
  case RuntimeNativeTypeKind::Signature:
    return "Signature";
  case RuntimeNativeTypeKind::Notebook:
    return "notebook";
  case RuntimeNativeTypeKind::NotebookStopwatch:
    return "notebook.ui.Stopwatch";
  case RuntimeNativeTypeKind::AudioCodec:
    return "notebook.ui.AudioCodec";
  case RuntimeNativeTypeKind::Benchmark:
    return "Benchmark";
  case RuntimeNativeTypeKind::Url:
    return "Url";
  case RuntimeNativeTypeKind::SecureRandom:
    return "SecureRandom";
  case RuntimeNativeTypeKind::ArgParser:
    return "ArgParser";
  case RuntimeNativeTypeKind::Regexp:
    return "Regexp";
  case RuntimeNativeTypeKind::Uuid:
    return "Uuid";
  case RuntimeNativeTypeKind::Time:
    return "Time";
  case RuntimeNativeTypeKind::TimePeriod:
    return "TimePeriod";
  case RuntimeNativeTypeKind::TimeZone:
    return "TimeZone";
  case RuntimeNativeTypeKind::Io:
    return "io";
  case RuntimeNativeTypeKind::TextBuffer:
    return "io.Buffer";
  case RuntimeNativeTypeKind::Logger:
    return "io.Logger";
  case RuntimeNativeTypeKind::Sputnik:
    return "Sputnik";
  case RuntimeNativeTypeKind::Ast:
    return "Ast";
  case RuntimeNativeTypeKind::Str:
    return "Str";
  case RuntimeNativeTypeKind::Int:
    return "Int";
  case RuntimeNativeTypeKind::BigInt:
    return "BigInt";
  case RuntimeNativeTypeKind::Float:
    return "Float";
  case RuntimeNativeTypeKind::Bool:
    return "Bool";
  case RuntimeNativeTypeKind::Symbol:
    return "Symbol";
  case RuntimeNativeTypeKind::Array:
    return "Array";
  case RuntimeNativeTypeKind::Tuple:
    return "Tuple";
  case RuntimeNativeTypeKind::Set:
    return "Set";
  case RuntimeNativeTypeKind::Map:
    return "Map";
  case RuntimeNativeTypeKind::StrictMap:
    return "StrictMap";
  case RuntimeNativeTypeKind::Null:
    return "Null";
  case RuntimeNativeTypeKind::Object:
    return "Object";
  case RuntimeNativeTypeKind::Range:
    return "Range";
  case RuntimeNativeTypeKind::Bytes:
    return "Bytes";
  case RuntimeNativeTypeKind::ByteBuffer:
    return "io.ByteBuffer";
  case RuntimeNativeTypeKind::ByteSlice:
    return "io.ByteSlice";
  case RuntimeNativeTypeKind::IoPipe:
    return "io.Pipe";
  case RuntimeNativeTypeKind::Fs:
    return "fs";
  case RuntimeNativeTypeKind::FsPath:
    return "fs.Path";
  case RuntimeNativeTypeKind::FsFile:
    return "fs.File";
  case RuntimeNativeTypeKind::Net:
    return "net";
  case RuntimeNativeTypeKind::NetEndpoint:
    return "net.Endpoint";
  case RuntimeNativeTypeKind::NetTcp:
    return "net.tcp";
  case RuntimeNativeTypeKind::NetUdp:
    return "net.udp";
  case RuntimeNativeTypeKind::NetUnix:
    return "net.unix";
  case RuntimeNativeTypeKind::NetHttp:
    return "net.http";
  case RuntimeNativeTypeKind::NetHttpClient:
    return "net.http.Client";
  case RuntimeNativeTypeKind::NetHttpRequest:
    return "net.http.Request";
  case RuntimeNativeTypeKind::NetHttpRequestBody:
    return "net.http.RequestBody";
  case RuntimeNativeTypeKind::NetHttpHeaders:
    return "net.http.Headers";
  case RuntimeNativeTypeKind::NetHttpServer:
    return "net.http.Server";
  case RuntimeNativeTypeKind::NetHttpServerRequest:
    return "net.http.ServerRequest";
  case RuntimeNativeTypeKind::NetHttpServerResponse:
    return "net.http.ServerResponse";
  case RuntimeNativeTypeKind::NetHttpJson:
    return "net.http.json";
  case RuntimeNativeTypeKind::NetHttpJsonGetJson:
    return "net.http.json.get_json";
  case RuntimeNativeTypeKind::NetHttpJsonPostJson:
    return "net.http.json.post_json";
  case RuntimeNativeTypeKind::NetHttpForm:
    return "net.http.form";
  case RuntimeNativeTypeKind::NetHttpFormBody:
    return "net.http.form.FormBody";
  }
  return "NativeType";
}

const char *native_function_name(RuntimeNativeFunctionKind kind) {
  switch (kind) {
  case RuntimeNativeFunctionKind::Print:
    return "print";
  case RuntimeNativeFunctionKind::P:
    return "p";
  case RuntimeNativeFunctionKind::Pp:
    return "pp";
  case RuntimeNativeFunctionKind::Desc:
    return "desc";
  case RuntimeNativeFunctionKind::ResultOk:
    return "Ok";
  case RuntimeNativeFunctionKind::ResultErr:
    return "Err";
  }
  return "native_function";
}

std::string big_int_to_decimal_string(const BigIntValue &value) {
  if (value.magnitude.empty()) {
    return "0";
  }
  // Work in base-2^32 half-limbs so the long division by 10^9 only needs
  // 64-bit accumulators (keeps -Wpedantic builds free of __int128).
  std::vector<std::uint32_t> mag;
  mag.reserve(value.magnitude.size() * 2U);
  for (std::uint64_t limb : value.magnitude) {
    mag.push_back(static_cast<std::uint32_t>(limb & 0xFFFFFFFFULL));
    mag.push_back(static_cast<std::uint32_t>(limb >> 32U));
  }
  while (!mag.empty() && mag.back() == 0U) {
    mag.pop_back();
  }
  constexpr std::uint64_t kChunk = 1000000000ULL;
  std::vector<std::uint32_t> chunks;
  while (!mag.empty()) {
    std::uint64_t remainder = 0;
    for (std::size_t i = mag.size(); i-- > 0;) {
      const std::uint64_t acc = (remainder << 32U) | mag[i];
      mag[i] = static_cast<std::uint32_t>(acc / kChunk);
      remainder = acc % kChunk;
    }
    while (!mag.empty() && mag.back() == 0U) {
      mag.pop_back();
    }
    chunks.push_back(static_cast<std::uint32_t>(remainder));
  }
  std::string out = value.negative ? "-" : "";
  out += std::to_string(chunks.back());
  for (std::size_t i = chunks.size() - 1; i-- > 0;) {
    const std::string part = std::to_string(chunks[i]);
    out += std::string(9U - part.size(), '0');
    out += part;
  }
  return out;
}

Value make_result_value(bool is_ok, Value payload) {
  auto result = std::make_shared<ResultValue>();
  result->is_ok = is_ok;
  result->payload = std::move(payload);
  return Value::result(std::move(result));
}

#ifndef SPUTNIK_VALUE_REPR_TAGGED
// ==== Variant Value method bodies (legacy 24-byte representation) ==========
void Value::reset() noexcept { payload.emplace<std::monostate>(); }

Value Value::null() { return {std::monostate{}}; }

Value Value::boolean(bool value) { return {value}; }

Value Value::integer(std::int64_t value) { return {value}; }

Value Value::floating(double value) { return {value}; }

Value Value::symbol(std::uint32_t symbol_id) {
  return {SymbolValue{symbol_id}};
}

Value Value::string(std::uint32_t string_id) {
  return {StringValue{string_id}};
}

Value
Value::heap_string(std::shared_ptr<RuntimeHeapStringValue> value) {
  return {std::move(value)};
}
Value Value::owned_string(std::string text) {
  auto owned = std::make_shared<RuntimeHeapStringValue>();
  owned->text = std::move(text);
  return Value::heap_string(std::move(owned));
}
const RuntimeHeapStringValue *Value::heap_string_ptr() const noexcept {
  const auto *owned = std::get_if<std::shared_ptr<RuntimeHeapStringValue>>(&payload);
  return owned ? owned->get() : nullptr;
}

Value Value::class_object(std::uint32_t class_index) {
  return {ClassObjectValue{class_index}};
}

Value Value::closure(IntrusivePtr<ClosureValue> value) {
  return {std::move(value)};
}

Value Value::instance(IntrusivePtr<InstanceValue> value) {
  return {std::move(value)};
}

Value Value::native_type(RuntimeNativeTypeKind kind) {
  return {NativeTypeValue{kind}};
}

Value Value::native_function(RuntimeNativeFunctionKind kind) {
  return {NativeFunctionValue{kind}};
}

Value Value::native_error_class(std::uint16_t error_id) {
  return {NativeErrorClassValue{error_id}};
}

Value Value::error_instance(std::shared_ptr<ErrorInstanceValue> value) {
  return {std::move(value)};
}

Value Value::native_error_namespace(
    std::shared_ptr<NativeErrorNamespaceValue> value) {
  return {std::move(value)};
}

Value Value::big_int(std::shared_ptr<BigIntValue> value) {
  return {std::move(value)};
}

Value Value::task_module(std::shared_ptr<RuntimeTaskModule> value) {
  return {std::move(value)};
}

Value Value::task_handle(std::shared_ptr<RuntimeTaskHandle> value) {
  return {std::move(value)};
}

Value Value::task_local(std::shared_ptr<RuntimeTaskLocal> value) {
  return {std::move(value)};
}

Value Value::channel(std::shared_ptr<RuntimeChannel> value) {
  return {std::move(value)};
}

Value Value::mutex(std::shared_ptr<RuntimeMutex> value) {
  return {std::move(value)};
}

Value Value::atomic(std::shared_ptr<RuntimeAtomic> value) {
  return {std::move(value)};
}

Value Value::barrier(std::shared_ptr<RuntimeBarrier> value) {
  return {std::move(value)};
}

Value Value::flow_module(std::shared_ptr<RuntimeFlowModule> value) {
  return {std::move(value)};
}

Value Value::io_value(std::shared_ptr<RuntimeIoValue> value) {
  return {std::move(value)};
}

Value Value::threaded_collection(
    std::shared_ptr<RuntimeThreadedCollection> value) {
  return {std::move(value)};
}

Value Value::text_writer(std::shared_ptr<RuntimeTextWriter> value) {
  return {std::move(value)};
}

Value Value::logger(std::shared_ptr<RuntimeLogger> value) {
  return {std::move(value)};
}

Value Value::watch_cell(std::shared_ptr<RuntimeWatchCell> value) {
  return {std::move(value)};
}

Value Value::watch_handle(std::shared_ptr<RuntimeWatchHandle> value) {
  return {std::move(value)};
}

Value Value::result(std::shared_ptr<ResultValue> value) {
  return {std::move(value)};
}

Value Value::arg_parser(std::shared_ptr<RuntimeArgParserValue> value) {
  return {std::move(value)};
}

Value Value::uuid(std::shared_ptr<RuntimeUuidValue> value) {
  return {std::move(value)};
}

Value Value::regexp_pattern(std::shared_ptr<RuntimeRegexpPatternValue> value) {
  return {std::move(value)};
}

Value Value::regexp_match(std::shared_ptr<RuntimeRegexpMatchValue> value) {
  return {std::move(value)};
}

Value Value::foreign_handle(std::shared_ptr<RuntimeForeignHandle> value) {
  return {std::move(value)};
}

Value Value::new_foreign_handle(RuntimeForeignHandle *&handle) {
  auto resource = std::make_shared<RuntimeForeignHandle>();
  handle = resource.get();
  return foreign_handle(std::move(resource));
}

Value Value::ast_node(std::shared_ptr<RuntimeAstNode> value) {
  return {std::move(value)};
}

Value Value::time(std::shared_ptr<RuntimeTimeValue> value) {
  return {std::move(value)};
}

Value Value::time_zone(std::shared_ptr<RuntimeTimeZoneValue> value) {
  return {std::move(value)};
}

Value Value::module_namespace(std::shared_ptr<ModuleNamespaceValue> value) {
  return {std::move(value)};
}

Value Value::time_period(std::shared_ptr<RuntimeTimePeriodValue> value) {
  return {std::move(value)};
}

bool Value::is_null() const {
  return std::holds_alternative<std::monostate>(payload);
}

bool Value::is_bool() const { return std::holds_alternative<bool>(payload); }

bool Value::is_integer() const {
  return std::holds_alternative<std::int64_t>(payload);
}

bool Value::is_float() const { return std::holds_alternative<double>(payload); }

bool Value::is_symbol() const {
  return std::holds_alternative<SymbolValue>(payload);
}

bool Value::is_string() const {
  return std::holds_alternative<StringValue>(payload) ||
         std::holds_alternative<std::shared_ptr<RuntimeHeapStringValue>>(
             payload);
}

bool Value::is_heap_string() const {
  return std::holds_alternative<std::shared_ptr<RuntimeHeapStringValue>>(
      payload);
}

bool Value::is_class_object() const {
  return std::holds_alternative<ClassObjectValue>(payload);
}

bool Value::is_closure() const {
  return std::holds_alternative<IntrusivePtr<ClosureValue>>(payload);
}

bool Value::is_instance_object() const {
  return std::holds_alternative<IntrusivePtr<InstanceValue>>(payload);
}

bool Value::is_list() const {
  return std::holds_alternative<IntrusivePtr<ListValue>>(payload);
}

bool Value::is_tuple() const {
  return std::holds_alternative<IntrusivePtr<TupleValue>>(payload);
}

bool Value::is_set() const {
  return std::holds_alternative<IntrusivePtr<SetValue>>(payload);
}

bool Value::is_map() const {
  return std::holds_alternative<IntrusivePtr<MapValue>>(payload);
}

bool Value::is_native_type() const {
  return std::holds_alternative<NativeTypeValue>(payload);
}

bool Value::is_native_function() const {
  return std::holds_alternative<NativeFunctionValue>(payload);
}

bool Value::is_native_error_class() const {
  return std::holds_alternative<NativeErrorClassValue>(payload);
}

bool Value::is_error_instance() const {
  return std::holds_alternative<std::shared_ptr<ErrorInstanceValue>>(payload);
}

bool Value::is_native_error_namespace() const {
  return std::holds_alternative<std::shared_ptr<NativeErrorNamespaceValue>>(
      payload);
}

bool Value::is_big_int() const {
  return std::holds_alternative<std::shared_ptr<BigIntValue>>(payload);
}

bool Value::is_task_module() const {
  return std::holds_alternative<std::shared_ptr<RuntimeTaskModule>>(payload);
}

bool Value::is_task_handle() const {
  return std::holds_alternative<std::shared_ptr<RuntimeTaskHandle>>(payload);
}

bool Value::is_task_local() const {
  return std::holds_alternative<std::shared_ptr<RuntimeTaskLocal>>(payload);
}

bool Value::is_channel() const {
  return std::holds_alternative<std::shared_ptr<RuntimeChannel>>(payload);
}

bool Value::is_mutex() const {
  return std::holds_alternative<std::shared_ptr<RuntimeMutex>>(payload);
}

bool Value::is_atomic() const {
  return std::holds_alternative<std::shared_ptr<RuntimeAtomic>>(payload);
}

bool Value::is_barrier() const {
  return std::holds_alternative<std::shared_ptr<RuntimeBarrier>>(payload);
}

bool Value::is_flow_module() const {
  return std::holds_alternative<std::shared_ptr<RuntimeFlowModule>>(payload);
}

bool Value::is_threaded_collection() const {
  return std::holds_alternative<std::shared_ptr<RuntimeThreadedCollection>>(
      payload);
}

bool Value::is_text_writer() const {
  return std::holds_alternative<std::shared_ptr<RuntimeTextWriter>>(payload);
}

bool Value::is_logger() const {
  return std::holds_alternative<std::shared_ptr<RuntimeLogger>>(payload);
}

bool Value::is_io_value() const {
  return std::holds_alternative<std::shared_ptr<RuntimeIoValue>>(payload);
}

bool Value::is_watch_cell() const {
  return std::holds_alternative<std::shared_ptr<RuntimeWatchCell>>(payload);
}

bool Value::is_watch_handle() const {
  return std::holds_alternative<std::shared_ptr<RuntimeWatchHandle>>(payload);
}

bool Value::is_result() const {
  return std::holds_alternative<std::shared_ptr<ResultValue>>(payload);
}

bool Value::is_arg_parser() const {
  return std::holds_alternative<std::shared_ptr<RuntimeArgParserValue>>(
      payload);
}

bool Value::is_uuid() const {
  return std::holds_alternative<std::shared_ptr<RuntimeUuidValue>>(payload);
}

bool Value::is_regexp_pattern() const {
  return std::holds_alternative<std::shared_ptr<RuntimeRegexpPatternValue>>(
      payload);
}

bool Value::is_regexp_match() const {
  return std::holds_alternative<std::shared_ptr<RuntimeRegexpMatchValue>>(
      payload);
}

bool Value::is_foreign_handle() const {
  return std::holds_alternative<std::shared_ptr<RuntimeForeignHandle>>(payload);
}

bool Value::is_ast_node() const {
  return std::holds_alternative<std::shared_ptr<RuntimeAstNode>>(payload);
}

bool Value::is_time() const {
  return std::holds_alternative<std::shared_ptr<RuntimeTimeValue>>(payload);
}

bool Value::is_time_zone() const {
  return std::holds_alternative<std::shared_ptr<RuntimeTimeZoneValue>>(payload);
}

bool Value::is_module_namespace() const {
  return std::holds_alternative<std::shared_ptr<ModuleNamespaceValue>>(payload);
}

bool Value::is_time_period() const {
  return std::holds_alternative<std::shared_ptr<RuntimeTimePeriodValue>>(
      payload);
}

bool Value::as_bool() const { return std::get<bool>(payload); }

std::int64_t Value::as_integer() const {
  return std::get<std::int64_t>(payload);
}

double Value::as_float() const { return std::get<double>(payload); }

SymbolValue Value::as_symbol() const { return std::get<SymbolValue>(payload); }

StringValue Value::as_string() const { return std::get<StringValue>(payload); }

std::shared_ptr<RuntimeHeapStringValue> Value::as_heap_string() const {
  return std::get<std::shared_ptr<RuntimeHeapStringValue>>(payload);
}

ClassObjectValue Value::as_class_object() const {
  return std::get<ClassObjectValue>(payload);
}

IntrusivePtr<ClosureValue> Value::as_closure() const {
  return std::get<IntrusivePtr<ClosureValue>>(payload);
}

IntrusivePtr<InstanceValue> Value::as_instance_object() const {
  return std::get<IntrusivePtr<InstanceValue>>(payload);
}

IntrusivePtr<ListValue> Value::as_list() const {
  return std::get<IntrusivePtr<ListValue>>(payload);
}

IntrusivePtr<TupleValue> Value::as_tuple() const {
  return std::get<IntrusivePtr<TupleValue>>(payload);
}

IntrusivePtr<SetValue> Value::as_set() const {
  return std::get<IntrusivePtr<SetValue>>(payload);
}

IntrusivePtr<MapValue> Value::as_map() const {
  return std::get<IntrusivePtr<MapValue>>(payload);
}

const ObjHeader *Value::heap_header_if() const {
  if (const auto *value = std::get_if<IntrusivePtr<ClosureValue>>(&payload)) {
    return *value == nullptr ? nullptr : &(*value)->header;
  }
  if (const auto *value =
          std::get_if<IntrusivePtr<InstanceValue>>(&payload)) {
    return *value == nullptr ? nullptr : &(*value)->header;
  }
  if (const auto *value = std::get_if<IntrusivePtr<ListValue>>(&payload)) {
    return *value == nullptr ? nullptr : &(*value)->header;
  }
  if (const auto *value = std::get_if<IntrusivePtr<TupleValue>>(&payload)) {
    return *value == nullptr ? nullptr : &(*value)->header;
  }
  if (const auto *value = std::get_if<IntrusivePtr<SetValue>>(&payload)) {
    return *value == nullptr ? nullptr : &(*value)->header;
  }
  if (const auto *value = std::get_if<IntrusivePtr<MapValue>>(&payload)) {
    return *value == nullptr ? nullptr : &(*value)->header;
  }
  return nullptr;
}

ObjHeader *Value::mutable_heap_header_if() const {
  return const_cast<ObjHeader *>(heap_header_if());
}

NativeTypeValue Value::as_native_type() const {
  return std::get<NativeTypeValue>(payload);
}

NativeFunctionValue Value::as_native_function() const {
  return std::get<NativeFunctionValue>(payload);
}

NativeErrorClassValue Value::as_native_error_class() const {
  return std::get<NativeErrorClassValue>(payload);
}

std::shared_ptr<ErrorInstanceValue> Value::as_error_instance() const {
  return std::get<std::shared_ptr<ErrorInstanceValue>>(payload);
}

std::shared_ptr<NativeErrorNamespaceValue>
Value::as_native_error_namespace() const {
  return std::get<std::shared_ptr<NativeErrorNamespaceValue>>(payload);
}

std::shared_ptr<BigIntValue> Value::as_big_int() const {
  return std::get<std::shared_ptr<BigIntValue>>(payload);
}

std::shared_ptr<RuntimeTaskModule> Value::as_task_module() const {
  return std::get<std::shared_ptr<RuntimeTaskModule>>(payload);
}

std::shared_ptr<RuntimeTaskHandle> Value::as_task_handle() const {
  return std::get<std::shared_ptr<RuntimeTaskHandle>>(payload);
}

std::shared_ptr<RuntimeTaskLocal> Value::as_task_local() const {
  return std::get<std::shared_ptr<RuntimeTaskLocal>>(payload);
}

std::shared_ptr<RuntimeChannel> Value::as_channel() const {
  return std::get<std::shared_ptr<RuntimeChannel>>(payload);
}

std::shared_ptr<RuntimeMutex> Value::as_mutex() const {
  return std::get<std::shared_ptr<RuntimeMutex>>(payload);
}

std::shared_ptr<RuntimeAtomic> Value::as_atomic() const {
  return std::get<std::shared_ptr<RuntimeAtomic>>(payload);
}

std::shared_ptr<RuntimeBarrier> Value::as_barrier() const {
  return std::get<std::shared_ptr<RuntimeBarrier>>(payload);
}

std::shared_ptr<RuntimeFlowModule> Value::as_flow_module() const {
  return std::get<std::shared_ptr<RuntimeFlowModule>>(payload);
}

std::shared_ptr<RuntimeThreadedCollection>
Value::as_threaded_collection() const {
  return std::get<std::shared_ptr<RuntimeThreadedCollection>>(payload);
}

std::shared_ptr<RuntimeTextWriter> Value::as_text_writer() const {
  return std::get<std::shared_ptr<RuntimeTextWriter>>(payload);
}

std::shared_ptr<RuntimeLogger> Value::as_logger() const {
  return std::get<std::shared_ptr<RuntimeLogger>>(payload);
}

std::shared_ptr<RuntimeIoValue> Value::as_io_value() const {
  return std::get<std::shared_ptr<RuntimeIoValue>>(payload);
}

std::shared_ptr<RuntimeWatchCell> Value::as_watch_cell() const {
  return std::get<std::shared_ptr<RuntimeWatchCell>>(payload);
}

std::shared_ptr<RuntimeWatchHandle> Value::as_watch_handle() const {
  return std::get<std::shared_ptr<RuntimeWatchHandle>>(payload);
}

std::shared_ptr<ResultValue> Value::as_result() const {
  return std::get<std::shared_ptr<ResultValue>>(payload);
}

const ResultValue *Value::result_ptr() const {
  const auto *result =
      std::get_if<std::shared_ptr<ResultValue>>(&payload);
  return result != nullptr ? result->get() : nullptr;
}

std::shared_ptr<RuntimeArgParserValue> Value::as_arg_parser() const {
  return std::get<std::shared_ptr<RuntimeArgParserValue>>(payload);
}

std::shared_ptr<RuntimeUuidValue> Value::as_uuid() const {
  return std::get<std::shared_ptr<RuntimeUuidValue>>(payload);
}

std::shared_ptr<RuntimeRegexpPatternValue> Value::as_regexp_pattern() const {
  return std::get<std::shared_ptr<RuntimeRegexpPatternValue>>(payload);
}

std::shared_ptr<RuntimeRegexpMatchValue> Value::as_regexp_match() const {
  return std::get<std::shared_ptr<RuntimeRegexpMatchValue>>(payload);
}

std::shared_ptr<RuntimeForeignHandle> Value::as_foreign_handle() const {
  return std::get<std::shared_ptr<RuntimeForeignHandle>>(payload);
}

std::shared_ptr<RuntimeAstNode> Value::as_ast_node() const {
  return std::get<std::shared_ptr<RuntimeAstNode>>(payload);
}

std::shared_ptr<RuntimeTimeValue> Value::as_time() const {
  return std::get<std::shared_ptr<RuntimeTimeValue>>(payload);
}

std::shared_ptr<RuntimeTimeZoneValue> Value::as_time_zone() const {
  return std::get<std::shared_ptr<RuntimeTimeZoneValue>>(payload);
}

std::shared_ptr<ModuleNamespaceValue> Value::as_module_namespace() const {
  return std::get<std::shared_ptr<ModuleNamespaceValue>>(payload);
}

std::shared_ptr<RuntimeTimePeriodValue> Value::as_time_period() const {
  return std::get<std::shared_ptr<RuntimeTimePeriodValue>>(payload);
}

Value Value::list(IntrusivePtr<ListValue> value) { return {std::move(value)}; }
Value Value::tuple(IntrusivePtr<TupleValue> value) {
  return {std::move(value)};
}
Value Value::set(IntrusivePtr<SetValue> value) { return {std::move(value)}; }
Value Value::map(IntrusivePtr<MapValue> value) { return {std::move(value)}; }

std::uint32_t Value::kind_index() const {
  return static_cast<std::uint32_t>(payload.index());
}

const std::int64_t *Value::integer_if() const {
  return std::get_if<std::int64_t>(&payload);
}

#else // SPUTNIK_VALUE_REPR_TAGGED
// ==== Tagged Value method bodies (default 16-byte representation) ===========

void Value::retain_payload(ValueTag tag, const Storage &storage) noexcept {
  if (tag >= ValueTag::Closure && tag <= ValueTag::Map) {
    if (storage.obj != nullptr) {
      storage.obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    }
  } else if (tag == ValueTag::Tail) {
    if (storage.tail != nullptr) {
      storage.tail->refcount.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

void Value::release_payload(ValueTag tag, Storage &storage) noexcept {
  if (tag >= ValueTag::Closure && tag <= ValueTag::Map) {
    if (storage.obj != nullptr) {
      runtime_heap_release_header(storage.obj);
    }
  } else if (tag == ValueTag::Tail) {
    if (storage.tail != nullptr &&
        storage.tail->refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      if (storage.tail->shared_owner) {
        // The alias owns the allocation containing this box. Break that
        // ownership on the final Value release; exported shared_ptr aliases
        // can still keep the resource and its tombstone alive.
        auto owner = std::move(storage.tail->ptr);
      } else {
        delete storage.tail;
      }
    }
  }
}

Value Value::make_tail(ValueTailKind kind, std::shared_ptr<void> ptr) {
  Value v;
  v.tag_ = ValueTag::Tail;
  v.u_.tail = new ValueTailBox(kind, std::move(ptr));
  return v;
}

Value Value::owned_string(std::string text) {
  struct Storage {
    RuntimeHeapStringValue resource;
    ValueTailBox box{ValueTailKind::HeapString, {}};
  };
  auto owner = std::make_shared<Storage>();
  owner->resource.text = std::move(text);
  owner->box.ptr = std::shared_ptr<RuntimeHeapStringValue>(owner, &owner->resource);
  owner->box.shared_owner = true;
  Value value;
  value.tag_ = ValueTag::Tail;
  value.u_.tail = &owner->box;
  return value;
}
const RuntimeHeapStringValue *Value::heap_string_ptr() const noexcept {
  return is_heap_string() ? static_cast<const RuntimeHeapStringValue *>(u_.tail->ptr.get()) : nullptr;
}

Value Value::new_foreign_handle(RuntimeForeignHandle *&handle) {
  struct Storage {
    RuntimeForeignHandle resource;
    ValueTailBox box{ValueTailKind::ForeignHandle, {}};
  };
  auto owner = std::make_shared<Storage>();
  handle = &owner->resource;
  owner->box.ptr = std::shared_ptr<RuntimeForeignHandle>(owner, handle);
  owner->box.shared_owner = true;
  Value value;
  value.tag_ = ValueTag::Tail;
  value.u_.tail = &owner->box;
  return value;
}

template <class T> Value Value::make_heap(ValueTag tag, IntrusivePtr<T> value) {
  Value v;
  v.tag_ = tag;
  T *p = value.release(); // adopt the +1 reference, no atomic
  v.u_.obj = (p != nullptr) ? &p->header : nullptr;
  return v;
}

// Heap kinds: stored inline as the embedded ObjHeader*; the tag names the
// concrete type. Factory adopts the IntrusivePtr's reference; accessor hands
// back a fresh owning IntrusivePtr (one incref, matching the variant get-copy).
#define X(name, is_fn, as_fn, Type, Tag)                                       \
  Value Value::name(IntrusivePtr<Type> value) {                                \
    return make_heap(ValueTag::Tag, std::move(value));                         \
  }                                                                            \
  IntrusivePtr<Type> Value::as_fn() const {                                    \
    if (u_.obj == nullptr) {                                                   \
      return {};                                                               \
    }                                                                          \
    Type *p = reinterpret_cast<Type *>(u_.obj);                                \
    runtime_heap_add_ref(p);                                                   \
    return IntrusivePtr<Type>(p, typename IntrusivePtr<Type>::Adopt{});        \
  }
SPUTNIK_VALUE_HEAP_KINDS(X)
#undef X

// Tail kinds: boxed behind a refcounted ValueTailBox; the box's ValueTailKind
// names the concrete shared_ptr type.
#define X(name, is_fn, as_fn, Type, Tag)                                       \
  Value Value::name(std::shared_ptr<Type> value) {                             \
    return make_tail(ValueTailKind::Tag, std::move(value));                    \
  }                                                                            \
  std::shared_ptr<Type> Value::as_fn() const {                                 \
    return std::static_pointer_cast<Type>(u_.tail->ptr);                       \
  }
SPUTNIK_VALUE_TAIL_KINDS(X)
#undef X

const ResultValue *Value::result_ptr() const {
  if (!is_result()) {
    return nullptr;
  }
  return static_cast<const ResultValue *>(u_.tail->ptr.get());
}

std::uint32_t Value::kind_index() const {
  if (tag_ == ValueTag::Tail && u_.tail != nullptr) {
    return 0x100u + static_cast<std::uint32_t>(u_.tail->kind);
  }
  return static_cast<std::uint32_t>(tag_);
}

#endif // SPUTNIK_VALUE_REPR_TAGGED

} // namespace sputnik::runtime
