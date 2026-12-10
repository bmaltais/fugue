### When to use
You want to change only one part of a 3D splat from **Object to 3D**: a face, a hand. Paint that part on a picture of the splat (a **Render Splat** view), and this node tells each Gaussian how much of it lies under the paint. A later node can then work on the selected Gaussians and leave the rest alone. No model runs and no GPU is needed.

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
