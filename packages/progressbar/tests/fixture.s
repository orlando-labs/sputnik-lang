package progressbar.tests

from progressbar import ProgressBar, with_progress

export main

def main():
  known = with_progress([1, 2, 3], desc: "known", throttle: 0).each |item|:
    item * 2
  if known != [1, 2, 3] or ProgressBar(total: 4, throttle: 0).inc!(2) != 2:
    raise ValueError("progressbar eager adapter regression")

  unknown = with_progress((1..3).lazy, desc: "unknown", throttle: 0)
  unknown.each |item|:
    item

  bar = ProgressBar(total: 4, throttle: 0, show_eta: true)
  if bar.eta != null or not bar.show_eta:
    raise ValueError("ETA must be unknown before progress")
  bar.inc!(1)
  task.sleep(0.01)
  if bar.eta == null or bar.eta <= 0 or not bar.text.contains?("ETA"):
    raise ValueError("running progress must estimate remaining time")
  bar.end
  if bar.eta != null or bar.text.contains?("ETA"):
    raise ValueError("early stop must not estimate remaining time")

  complete = ProgressBar(total: 2, throttle: 0, show_eta: true)
  complete.inc!(3)
  complete.end
  if complete.eta != 0.0:
    raise ValueError("completed and overshot bars must have zero ETA")
  hidden = ProgressBar(total: 2, throttle: 0)
  hidden.inc!()
  task.sleep(0.01)
  if hidden.show_eta or hidden.text.contains?("ETA") or hidden.eta == null:
    raise ValueError("ETA visibility must not disable calculation")
  hidden.end
  if ProgressBar(show_eta: true).eta != null or ProgressBar(total: 0, show_eta: true).eta != null:
    raise ValueError("unknown and zero totals must not invent an ETA")
  [1, 2].with_progress(show_eta: true, throttle: 0).each |item|: item
  with_progress([1, 2], show_eta: true, throttle: 0).each |item|: item
  try:
    ProgressBar(show_eta: "yes")
    raise ValueError("invalid ETA visibility accepted")
  rescue TypeError:
    null
  print("PASS progressbar ETA and adapters")
  0
