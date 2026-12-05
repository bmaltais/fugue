### When to use
Join or cut masks: **add** for both areas, **subtract** to remove the source from the destination, **and** for only where they overlap.

### Pitfalls
- The default, **multiply**, keeps only where both are white.
- **and**, **or** and **xor** first round every pixel to black or white, so soft edges become hard.
- The source is not stretched. It is placed at **x**, **y**, and outside it the destination is unchanged.
