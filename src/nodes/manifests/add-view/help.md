### When to use
You make pictures of a 3D character (repaints of a render, a close-up of the face) that a later refinement should train from. Put one **Add View** after each picture; they keep the pictures with their cameras in the character's folder, so the refinement reads them from there instead of from wired lists.

### What is written
In Documents/Fugue/characters/<name>: the picture as `views/<id>.png` (with its transparency) and an entry of `views.json` with its camera (yaw, pitch, roll, distance, target, lens), window, weight, fade and whether it is enabled. The folder is made when the character is new; a folder with only views is fine, the splat comes later with Save Character.

### Adding again
The id is made from the picture, the camera and the window. Adding the same ones again keeps one entry, with the weight, fade and Enabled of the last run, in the same place in the list. Another camera or another picture is a new entry. To drop a view, delete its entry and file by hand.

### Several in a row
Wire each Add View's **Character** output to the next one's Character input. They then run one after another; two with no link between them may run at the same time and each still adds its own entry.

### Pitfalls
- The picture needs transparency: put Remove Background before it.
- The window and camera are the ones the picture was made for (Render Splat's numbers). Wire Render Splat's **Camera** output to **Camera** and they are exactly its camera and window; with it linked, the numbers on this node do nothing. Crop's fractions wire straight into x, y, w and h.
- The name is a plain folder name: no `/`, no `..`, no dot first, 64 characters at most.
