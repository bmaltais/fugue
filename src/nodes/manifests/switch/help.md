### When to use
Choose between two ways of making a value: only what feeds the chosen side runs, so the other costs nothing.

### Pitfalls
- The chosen side must have a value. With nothing linked to it the run fails with `switch_empty`.
- Both sides must be the same kind: one value, or a list.
- To send one value down one of two paths instead, use **Route**.
