### When to use
Put an edited or generated part back onto an original: the original as **destination**, the new picture as **source**, and a mask that is white where the new one should show.

### Pitfalls
- With no mask all of the source is pasted.
- The source is placed at **x**, **y** at its own size, unless **Resize source** is on. What passes the destination's edge is cut.
- After an edit model, link a **Change Mask** into **mask**, or use **Keep unchanged areas**, which does the whole job.
