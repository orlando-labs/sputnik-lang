package test.str_table
export main
native def table(mode as Int) from "table_make"
native def visit(rows, keys, snapshot, callback) from "table_visit"
def check(value): raise ValueError("string table ABI regression") unless value

def check_field(field, letter):
  check(field == letter + Hex.decode("00").to_str + letter * 46)

def check_table_lifetime():
  table_rows = table(8)
  row = table_rows[33]
  field = table_rows[96][0]
  table_rows.clear!
  check_field(row[0], "h")
  check_field(field, "s")
  row.push!(row)
  check_field(row[1][0], "h")
  row.clear!
  worker = task.spawn:
    worker_rows = table(8)
    worker_rows[65][0]
  check_field(worker.wait(), "n")

def main():
  rows = table(0)
  check(rows == [["abc", Hex.decode("610062").to_str], [], ["я", ""]])
  rows[0][0] = "changed"
  rows[1].push!("independent")
  check(rows[2] == ["я", ""] and rows[0][1].bytes.hex == "610062")
  check(table(5) == [])
  many = table(6)
  check(many.count == 4096 and many[0] == ["abc"] and many[-1] == ["abc"])
  many[0][0] = "own array"
  check(many[1] == ["abc"])
  check_table_lifetime()
  [1, 2, 3, 4, 7].each |mode|:
    rejected = false
    try:
      table(mode)
    rescue ArgumentError:
      rejected = true
    check(rejected)
  check(table(0)[0][0] == "abc")
  fields = [["a", "1"], ["b", "2"]]
  seen = []
  callback = |row|: seen.push!(row)
  check(visit(fields, null, null, (&callback)) == [2, 2] and seen == fields)
  seen = []
  check(visit(fields, ["name", "value"], ["name", "value"], (&callback)) == [2, 2])
  check(seen == [{"name": "a", "value": "1"}, {"name": "b", "value": "2"}])
  seen[0]["name"] = "independent"
  check(fields[0][0] == "a" and seen[1]["name"] == "b")
  check(visit([["a"]], ["x", "y"], ["x", "y"], (&callback)) == [0, 0])
  keys = ["x", "y"]
  callback = |row|: keys[0] = "changed"
  check(visit(fields, keys, ["x", "y"], (&callback)) == [1, 1])
  print "PASS string table ABI, copy ownership, NUL, Unicode, empty rows and malformed inputs"
  0
