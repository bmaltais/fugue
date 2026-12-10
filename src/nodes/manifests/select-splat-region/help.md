### When to use
You want to change only one part of a 3D splat from **Object to 3D**: a face, a hand. Paint that part on the node's own 3D view, or on a picture of the splat (a **Render Splat** view) wired to **Mask**, and this node tells each Gaussian how much of it lies under the paint. A later node can then work on the selected Gaussians and leave the rest alone. No model runs and no GPU is needed.

### Paint it on the node
Run the node once (**Show splat**). Its face is then the splat in 3D with a tool strip at the left:
- **Rotate** turns the view as in any 3D view.
- **Frame** drags a box that fills the mask (Alt erases).
- **Brush** and **Eraser** paint and remove by hand.

The paint is kept with the node. Run again, and the selected Gaussians show pink on the face, so you can add to them or take from them. While Frame, Brush or Eraser is current the view holds still (keys, wheel and pinch do not turn it); pick Rotate to turn it. Turning the view, or changing a camera or window number, takes the paint away (Ctrl+Z brings it back). The paint is only read on the view it was painted on: if a camera or number is linked or changed from outside afterwards, Run says the mask was painted from another view: unlink what moved it, undo the change, or clear the painted mask and paint it again. **Clear mask** empties it, and stays on the face while painting is off. With no paint and nothing wired to **Mask** the node selects nothing. Wire a mask and the node uses that instead of the paint. Wire a **Camera** or a number into the camera or window and the paint tools are off (a stored mask can still be cleared).

### The camera
Wire the **Camera** output of the Render Splat that made the view to **Camera**: it is then exactly that camera and window, and the numbers on this node do nothing. Without it, set the same Yaw, Pitch, Distance, Roll, target and window as the Render Splat view the mask was painted on. The splat is drawn from that camera at the mask's size, so the mask and the view have the same pixels. A mask painted on another view selects the wrong Gaussians.

### What you get
- **Region:** the splat with a weight from 0 to 1 for each Gaussian saved in it. It still loads and draws as a plain splat everywhere else. Feed it to a node that takes a selection.
- **Preview:** the view with the selected Gaussians tinted pink, so you can see what was taken.

### What is selected
A Gaussian's weight is the share of what it shows in the view that lies under the mask. A Gaussian that the view hides behind another one, or that is mostly outside the picture, gets 0: a mask on a face does not take the back of the head behind it. To take the back of the head, paint it on a view from behind and pass the first Region on.

### Tips
- **Feather** blurs the mask's edge, so the Gaussians on the edge get a weight between 0 and 1, and the selection fades out instead of ending in a line.
- **Earlier region:** wire the Region output of a first pass of this same splat to add a second view. Each Gaussian keeps the larger of its two weights. A splat with another number of Gaussians, or one that carries no selection, is refused.
