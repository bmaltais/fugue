### When to use
You have a 3D object you are happy with (after Object to 3D, Straighten Splat or any refinement) and want it again tomorrow without making it again. Put Save Character at the end of the workflow; **Load Character** in another workflow gets it back.

### What is kept
A folder named after the character in Documents/Fugue/characters: `splat.ply` (the file as it is), `photo.png` and `matte.png` when you wire them, and `meta.json` with the camera the splat carries, the name, the time, Fugue's version and your notes. Nothing else is written. The views that **Add View** keeps in the same folder (`views/` and `views.json`) are never touched, Overwrite or not.

### Overwrite
A name already used is not replaced: the node stops and says so. A folder that holds only views (made by Add View, no splat yet) is not a saved character: the splat is written into it without Overwrite. Turn **Overwrite** on to replace it. A photo or matte you do not wire this time is taken away, so a character is never half the old one and half the new.

### Pitfalls
- The name is a plain folder name: no `/`, no `..`, no dot first, 64 characters at most.
- Wire the **photo** and the **matte** if you will want them later; the splat alone has neither.
