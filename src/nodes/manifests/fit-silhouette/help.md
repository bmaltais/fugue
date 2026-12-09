### When to use
A cut-out came back a little larger, smaller or off to one side of the outline it should fill, and the textures differ too much for **Align to Original** to measure it: a repaint of a render, for example.

### Wiring
The cut-out (a picture with alpha) into **image**, the render or its mask into **reference**; the **image** output goes on to whatever needed the two to line up, **mask** is its new outline.

### Pitfalls
- Only the outline is matched (scale and shift, not rotation or bending), so the cut-out must already have its alpha.
- A reference without alpha is read as a mask: white is the shape.
- When the best fit adds less than **Min gain**, the picture is passed through unchanged with a warning. A picture that already fits is passed through with no warning.
- The picture is moved once, with bilinear sampling, so a large scale-up is a little softer.
