# progressbar

`progressbar` is a host-neutral Sputnik package for long-running loops. It
renders a tqdm-like line to logical stderr and publishes the same absolute
state to the optional notebook live receiver.

```sputnik
from progressbar import ProgressBar

bar = ProgressBar(total: 100500, desc: "Training", throttle: 0.2, show_eta: true)
bar.inc!()
bar.inc!(5)
bar.end
```

`throttle` is seconds between ordinary updates. Start and end snapshots always
flush. `total: null` keeps the total unknown: the bar shows a count and never
invents a percentage. `end` is idempotent and never changes the count.
`inc!` has an optional argument, so Sputnik requires `inc!()` for its default
increment; `end` is syntactically nullary and can be called bare.

`show_eta: true` appends remaining time to the console renderer. It defaults to
`false` to preserve existing output and is also accepted by `ProgressEnumerable`,
`with_progress(...)`, and `source.with_progress(...)`. `bar.show_eta` reads the
setting. `bar.eta` returns a `Float` in seconds, independently of visibility,
using the average completion rate measured with the monotonic clock:
`elapsed_seconds * (total - current) / current`.

ETA is `null` before any progress, with an unknown or zero total, and after an
early stop; it is `0.0` when a known positive total has been reached or exceeded.
Throttling limits output only: `bar.eta` always uses the current elapsed time.
The estimate assumes future work takes about as long as completed work.

In Sputnik Notebook, enable **Show ETA** in the board progress component's
settings. The notebook estimates remaining time from its live count and elapsed
time, so this also works with older packages and the low-level hook. The saved
component flag `show_eta` controls notebook presentation independently of the
package's console setting. Stopped, finished and indeterminate notebook bars
do not display an ETA. The live hook signature is unchanged.

The lazy adapter counts successful block completions and closes the bar on
normal return, error, or cancellation:

```sputnik
from progressbar import ProgressBar

(1..100).with_progress(desc: "Processing", throttle: 0.2, show_eta: true).each |item|:
  process(item)
```

`with_progress(source, ...)` is also available when a source does not expose
the convenience method. Import it with `from progressbar import with_progress`.
Array, Tuple, Set and Range sources advertise their
known size; other sources remain unknown without exhausting a lazy or infinite
iterator. The VM convenience method forwards to the imported Sputnik
`ProgressEnumerable`; iteration and counting stay in Sputnik. These hooks are
currently VM APIs, not standalone native-codegen APIs.

The notebook hook has the following intentionally small contract:

```sputnik
notebook.progress("progress-1", 12, 100, "Training", false)
```

The hook returns `false` outside a notebook so the package renders to stderr,
or `true` when accepted by the notebook receiver. Payload errors and closed
runs are errors, not silently discarded. At this low-level boundary, a total
of zero means indeterminate. Ending early never displays a false 100%.
