### When to use
An edit model redrew the whole picture and you want to keep only what it really changed.

### Wiring
**Align to Original** into **edited** if the model shifts the picture, then the **mask** output into **Composite Masked**. **Keep Unchanged** is those steps as one node.

### Tuning
- Parts of the change are missed: lower **threshold**.
- Noise is picked up: raise **threshold** or **min_area**.
- The old object shows at the edge: raise **grow**.

The **preview** output tints what the mask keeps red.
