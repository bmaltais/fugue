### When to use
To cut a picture by drawing a rectangle over it: drag the frame on the node, or double click it for the full-size window. The cut keeps the picture's own pixels and its alpha. A rectangle that runs past the edge stops at the edge.

### The box as fractions
FX, FY, FW and FH give the box that was really cut (after the edge) as fractions of the picture: left and top over its width and height, then the box's width and height over the picture's. Cutting (1000, 300, 2000, 900) from a 4000 x 3000 picture gives 0.25, 0.1, 0.5 and 0.3. They are the window numbers Render Splat and Splat Refine take, so a rectangle placed by eye also gives the window of a zoomed view of the same part, whatever the picture's size.

To write them as text, for example the views_json of Splat Refine: pass each through **Number to Text**, then into a **Text Template** (up to six inputs, `{a}` to `{f}`) whose template is the JSON with doubled braces, for instance `[{{"x": {a}, "y": {b}, "w": {c}, "h": {d}}}]`. Nothing turns a number into text by itself.
