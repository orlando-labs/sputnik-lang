# Notebook UI channels

`Figure(source, shadow: true)` adds a soft shadow below a plot in the notebook
viewer. The source can be a plot Figure, Figure3D, or PNG Rendered:

```sputnik
import plot
from notebook.ui import Figure

p = plot.figure().line([[0, 1], [1, 2]])
notebook.show(Figure(p, shadow: true), id: "curve")
p.save("curve.png")  # Original size and pixels, without the viewer's shadow.
```

The same property applies on sheets and boards, including live updates. The
board component inspector offers **Figure shadow → From figure / On / Off**;
an explicit board value overrides the published setting for that component.
Saving, sharing, and importing image files never bake in this decoration.

For an attached legend, pass `legend: [{name: "train", color: "#a7513f"}]`
to `Figure`. This keeps the source as a numerical interactive scene; it does
not flatten the plot into an image. The host redraws the legend independently
of the selected axes, and includes it when saving the current view as PNG.

`DataTableView` separates tabular data from publication and supports text exports:

```sputnik
from notebook.ui import DataTableView

view = DataTableView([{name: "Alpha", count: 3}], columns: [:name, :count])
notebook.show(view, id: "items", caption: "Items")
csv = view.to_csv()
markdown = view.to_markdown()
42
```

Constructing/exporting works outside a notebook. `notebook.show` copies a bounded,
typed snapshot to the active cell; tables appear on the sheet and in Data Table
board components. Their menus copy/save CSV and Markdown for visible rows.
See the [DataTableView API](../../../sputnik-notebook/docs/engineering/notebook-data-table-view.md)
for data shapes, columns, live replacement, limits and export scope.

Board components declare channel IDs and layout. Sputnik code publishes data:

```sputnik
from notebook.ui import publish_point, image, publish_image, publish_images, add_image, clear_images, read_image, read_images

publish_point("loss", step, value)
publish_image("photo", image(fs.read_bytes("photo.png"), caption: "A frame"))
publish_images("gallery", [image([0, 80, 160, 255], width: 2, height: 2,
  format: :gray, caption: "Grayscale")], caption: "The whole series")
add_image("gallery", image(fs.read_bytes("photo.jpg"), format: :jpeg, caption: "Another frame"))
clear_images("gallery")
```

Images accept PNG/JPEG bytes (dimensions inferred), or raw `:gray`, `:rgb`,
`:rgba` bytes/arrays of Int samples in 0..255 with explicit dimensions.
Publish replaces a channel; add appends and preserves the series caption
unless `caption:` is supplied. Caption on `image` belongs to that frame.
Publication requires an active notebook run and produces runtime output.

Image/Image Carousel settings independently enable file saving, importing and
editing, and sheet reads. Imported/edited collections persist in the project.
With reading enabled, `read_image("gallery")` returns the selected descriptor
(or null for an empty channel), `read_image("gallery", index: 0)` selects an
explicit zero-based index, and `read_images("gallery")` returns the ordered
Array. Descriptors include `data` (encoded Bytes), `width`, `height`, `format`,
`caption`, `series_caption`, and `index`, and can be published again directly.

See the [native notebook image API](../../../sputnik-notebook/docs/engineering/notebook-board-images.md)
for sizing, lifecycle, limits and the MNIST example.
