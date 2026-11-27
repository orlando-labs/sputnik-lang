package test.text_output

export main

native def capture_one(expected, callback) from "output.capture_one"

def check_write(expected, &block): capture_one(expected, (&block))

def main():
  check_write("hello\n"): print("hello")
  check_write("left\nright\n"): print("left", "right")
  check_write("a\nb\n"): print("a\nb")
  check_write("\n"): print("")
  check_write("\n"): print()
  printer = &print
  check_write("callable\n"): printer("callable")
  check_write("explicit\n"): print("explicit", to: io.stdout())
  check_write("writer\n"): io.stdout().write_line("writer")
  check_write("\n"): io.stdout().write_line()
  print("PASS atomic text output")
