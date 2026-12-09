### When to use
The splat of a person shot from below, or with a wide lens, leans back: in a side view the figure falls away from the camera. Put this node after **Object to 3D** and before the nodes that draw the splat (**Render Splat**, a 3D view) to stand it upright.

### Lean
- **Unset (automatic):** the node measures how far the splat's long axis leans, seen from the side, and turns it upright only when that is over 8 degrees. A natural posture (about 5 degrees) is left alone and the splat is passed on untouched. **Automatic only makes sense for a subject standing upright**: a lying, sitting, bent or wide subject has no upright axis to find, so type the angle instead.
- **A number:** the figure is turned by exactly that many degrees about its horizontal axis, whatever it measured. A positive number brings the top towards the camera. 0 turns the node off.

### What stays the same
The photo's own view, the one Object to 3D shows, is the same picture before and after: the camera's pitch is lowered by the angle the splat was turned. Only the other views change. The angle that was applied is kept in the splat's meta (`straighten.lean`).
