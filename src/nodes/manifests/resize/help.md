### When to use
You want a picture at a size you give, or at a size a model takes. With **Width** and **Height** it is the usual resize. With both at 0 it keeps the picture's own size, and **Multiple of** and **Max megapixels** can still change it.

### Size it for a model
Leave **Width** and **Height** at 0, set **Multiple of** to 32 and **Max megapixels** to 16. The picture keeps its shape, is brought under 4096 x 4096 if it is bigger, and each side is floored to the 32 grid. 1001 x 1999 gives 992 x 1984; 6000 x 6000 gives 4096 x 4096. Ideogram 4.6 edits read their references this way, and the **Width** and **Height** outputs give the size to wire into an Empty Latent.

### Order and rounding
**Fit** works out the size first, then **Max megapixels** shrinks it, then **Multiple of** floors each side (never up, but a side is at least one multiple). The flooring takes less than one multiple off a side by stretching, not cropping (**Cover** still crops to the final shape). A cap of 0 and a multiple of 1 do nothing, so a workflow made with Resize 1.0.0 gives the same pictures.
