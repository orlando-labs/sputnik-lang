"""Check row callbacks, JSONL buffer boundaries and VM/native error parity."""
import json
import subprocess
import sys
import tempfile
from pathlib import Path


compiler = Path(sys.argv[1]).resolve()
source = '''def check(ok):
  raise ValueError("row stream regression") unless ok

def guarded():
  seen = 0
  total = 0
  failed = false
  try:
    Json.stream_parse_file("guard.jsonl", jsonl: true) |row|:
      seen = seen + 1
      total = total + row[:n] % 4 + row[:text].length
      raise ValueError("last row") if row[:n] != seen
      seen
  rescue ValueError |error|:
    failed = error.message == "last row"
  check(failed and seen == 4 and total == 10 + (-1 % 4))

def fields():
  kept = []
  n = Json.stream_parse_file("long.jsonl", jsonl: true) |row|:
    kept.push!(row)
  check(n == 3 and kept[0][:text].length == LONG_LENGTH)
  check(kept[1][:text] == "second" and kept[1][:n] == 2)
  check(kept[2][:text] == "third" and kept[2][:n] == 3)
  kept[1][:n] = 70
  check(kept[0][:n] == 1 and kept[2][:n] == 3)
  seen = 0
  failed = false
  try:
    Json.stream_parse_file("invalid.jsonl", jsonl: true) |row|:
      seen = seen + row[:n]
  rescue JsonParseError:
    failed = true
  check(failed and seen == 1)

guarded()
fields()
42
'''

with tempfile.TemporaryDirectory(prefix="sputnik-row-stream-") as tmp:
    work = Path(tmp)
    prefix = '{"n":1,"text":"'
    pad = "a" * (65535 - len(prefix))
    # First UTF-8 character straddles the 64 KiB read, last line has no LF.
    long_row = prefix + pad + 'Я"}'
    (work / "long.jsonl").write_text(long_row + '\n \t\r\n{"text":"second","n":2}\n'
                                     + r'{"n":99,"n":3,"te\u0078t":"third"}', encoding="utf-8")
    (work / "invalid.jsonl").write_text(long_row + '\n \t\n{"n":2,}', encoding="utf-8")
    (work / "guard.jsonl").write_text('{"n":1,"text":"я"}\n{"text":"x","n":2}\n'
                                      '{"n":9,"n":3,"text":"z"}\n{"n":-1,"text":"q"}\n')
    program = work / "rows.s"
    program.write_text(source.replace("LONG_LENGTH", str(len(pad) + 1)))
    binary = work / "rows"
    def run(*args, timeout=60):
        p = subprocess.run(args, cwd=work, capture_output=True, text=True, timeout=timeout)
        assert p.returncode == 0, (p.stdout, p.stderr)
        return p.stdout

    assert run(compiler, "run", program, "--grant", "fs.read") == "42\n"
    report = json.loads(run(compiler, "build", program, "--target", "native-debug", "--entry", "init",
                            "--grant", "fs.read", "--require-full-native", "-o", binary, timeout=300))
    assert report["native_vm_independent"] and report["native_full_coverage"]
    assert "goto row_miss;" in Path(report["native_source"]).read_text()
    assert run(binary) == "42\n"
    print("JSONL boundaries, duplicate keys, guarded captures and errors: VM/native passed")
