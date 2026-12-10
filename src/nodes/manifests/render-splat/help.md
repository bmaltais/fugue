### When to use
You have a splat from **Object to 3D** and want pictures of it from chosen cameras: the references for an edit model's repaint rounds, or a close-up of one part. Wire the splat in and set the camera; no model runs and no GPU is needed.

### The camera
Yaw, Pitch, Distance, Roll and the target are Object to 3D's numbers, so the same numbers give the same view. With all of them at 0 (Distance 1) and the whole window, the picture is Object to 3D's own.

### Pick the camera by hand
The node shows the splat on its face, like Object to 3D. Press **Show splat** once, then drag it to turn the splat to the view you want; Yaw, Pitch and the other numbers follow your hand. Run draws the picture from that camera. Wire the **Camera** output to **Select Splat Region** or **Add View** to give them exactly this camera and window, so a mask painted on this picture lines up with the splat.

### The window
The window is a part of the view: its left and top edges and its width and height, as fractions of the whole view. A head at the top of a standing figure is about Window left 0.35, Window top 0, Window width 0.3, Window height 0.2.

The window is drawn at the output size by moving the camera's frame onto it, so a small window gets all of the picture's pixels and shows the splat's detail, where cutting the same part out of a whole-view picture would give a few blurry pixels. Leave Width and Height at 0 to get the window at the whole view's size; set one to fix it, and the other follows the window's proportions.

### Tips
- The mask is the splat's own alpha: use it to cut the picture out or as the matte for a repaint.
- A very large Width or Height takes time and memory: 4096 a side is the most.
