### When to use
You have a 360 panorama (a photosphere, a beach or a room shot all round) and want ordinary pictures framed out of it: shots to use as inputs for other workflows, references for an edit model, or just the best frame of the scene.

### Look and take views
The node shows the panorama on its face. **Drag** to look around, turn the **wheel** to zoom (the focal length changes) and the frame shows the shape the picture will have. Press **Add view** to keep the camera as a view; each view is a chip: click one to look through it, change it (its camera, focal length or aspect ratio) or remove it. Run makes one picture per view and puts them out as a list, in order, even for one view.

### Conventions
- **Panorama**: equirectangular, 2:1, its middle column straight ahead. A picture of another shape is refused before Run.
- **Yaw** turns right (+) or left. **Pitch** looks up (+) or down, -90 to 90. **Roll** turns the camera clockwise (+) about its view, so the scene turns the other way, as in 3D View. (Hugin and PTGui roll the picture, so their sign is the opposite.) Yaw 0, Pitch 0 is the panorama's middle; Yaw 180 is the opposite side, across the picture's edge.
- **Focal length** is 35 mm equivalent, 10 to 200: the view's long side is the 36 mm side of a 35 mm frame, as in Blender with its sensor fit on Auto. The field of view along the long side is 2 x atan(18 / focal): 24 mm is 74 degrees, 50 mm 40, 14 mm 104. The node shows it beside the focal length.
- **Aspect ratio** is the shape of the frame (1:1, 16:9, 3:2 ...); **Size** is the long side in pixels for every view.
- The views are straight-lined (rectilinear), so a wide lens stretches the edges, as a real one does.

### Quality
Pixels are read with a bicubic kernel, wrapped across the panorama's edge and over the poles, and each pixel averages several samples where it covers many panorama pixels, so a wide view of a big panorama has no jagged lines. A view that asks for more pixels per degree than the panorama holds still runs, but a warning says it will look soft: use a bigger panorama, a smaller Size or a wider lens.
