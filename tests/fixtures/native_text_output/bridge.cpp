#include "runtime/sputnik_ext.h"
#include "runtime/text.h"
#include <string>

extern "C" SputnikStatus output_capture_one(
    SputnikCtx *cx, const SputnikValue *args, size_t count, SputnikValue *out) {
  const char *text = nullptr;
  size_t size = 0;
  if (count != 2 || !sputnik_str_view(cx, args[0], &text, &size))
    return sputnik_fault(cx, "TypeError", "expected text and callback");
  const std::string expected(text, size);
  const auto writer = sputnik::runtime::RuntimeTextWriter::cell_stream("stdout");
  {
    sputnik::runtime::RuntimeOutputScope scope(writer, {});
    const auto status = sputnik_call_block(cx, args[1], nullptr, 0, out);
    if (status != SPUTNIK_OK) return status;
  }
  const auto events = writer->events();
  if (events.size() != 1 || events[0].text != expected)
    return sputnik_fault(cx, "ValueError", "output call was split into writes");
  return SPUTNIK_OK;
}
