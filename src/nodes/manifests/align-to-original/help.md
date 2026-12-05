### When to use
An edit model shifted or zoomed the picture by a few pixels, so a composite or a comparison does not line up.

### Wiring
The edit into **image**, the picture it was made from into **original**, then on to **Change Mask** or **Composite Masked**.

### Pitfalls
- Both pictures must be the same size: **original** has to be at the edit's size, so resize the original first if the edit model changed the size.
- A change larger than **Max shift** or **Max scale** is left as it is, with a warning.
- When much of the picture changed, link a mask of the changed area so it is left out of the measure.
