### When to use
An edit model redrew the whole picture and you want to keep only what it really changed.

### Wiring
**Align to Original** into **edited** if the model shifts the picture, then the **mask** output into **Composite Masked**. **Keep unchanged areas** is those steps as one node.

### Tuning
- Parts of the change are missed: lower **Threshold**.
- Noise is picked up: raise **Threshold** or **Smallest change**.
- The old object shows at the edge: raise **Margin**.

The **preview** output tints what the mask keeps red.
