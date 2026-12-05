### When to use
A mask is already in a picture: a black and white file (use **red**), or its transparency (**alpha**).

### Pitfalls
- With **alpha**, opaque pixels are white. **Load Image**'s mask output is the other way round: its transparent part is white. Add **Invert Mask** if you need one from the other.
- A picture with no alpha channel gives an all-white mask.
