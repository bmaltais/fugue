### When to use
You have a 360 panorama (a photosphere, a beach or a room shot all round) and want ordinary pictures framed out of it: shots to use as inputs for other workflows, references for an edit model, or just the best frame of the scene.

### Look around and take views
The node's face shows the view you are taking, live, through the panorama linked to **360 picture** (the face needs a graphics card; without one it says so, and the node still runs).
- **Drag** to look around: the picture follows your pointer, so dragging left turns you to the right. **Wheel** zooms: the focal length changes (10 to 200 mm). **Shift + wheel** rolls the camera, a degree a notch. With the face focused (click it, or Tab), the arrows look around, **+** and **-** zoom, Escape gives the keys back to the graph. While the node is not selected, hold Alt for the wheel, so a plain wheel still moves the canvas.
- The picture is drawn in a frame of the view's **aspect ratio** (the menu at the top right: 1:1, 16:9, 3:2, 9:16 ...). Above it, the **focal length** (35 mm equivalent: click it and type a number) and the field of view it gives along the frame's long side: the width of a landscape view, the height of a portrait one.
- **Add view** keeps the camera as it is and starts another view from it, so you can turn it, zoom or change its shape. Every view is a numbered chip below the picture: click one to look through it again and change it, and press the bin to remove it (one view always stays). Each drag, wheel run, new view, choice and removal is one step to undo.
- Run makes one picture per view and puts them out as a list, in the chips' order, even for one view. A picture is the kernel's own bicubic work, a little sharper than the live look.

### Conventions
- **Panorama**: equirectangular, 2:1 (within 1 % of its width, and always within 2 pixels), its middle column straight ahead. A picture of another shape is refused before Run.
- **Yaw** turns right (+) or left. **Pitch** looks up (+) or down, -90 to 90. **Roll** turns the camera clockwise (+) about its view, so the scene turns the other way, as in 3D View. (Hugin and PTGui roll the picture, so their sign is the opposite.) Yaw 0, Pitch 0 is the panorama's middle; Yaw 180 is the opposite side, across the picture's edge.
- **Focal length** is 35 mm equivalent, 10 to 200: the view's long side is the 36 mm side of a 35 mm frame, as in Blender with its sensor fit on Auto. The field of view along the long side is 2 x atan(18 / focal): 24 mm is 74 degrees, 50 mm 40, 14 mm 104. The node shows it beside the focal length.
- **Aspect ratio** is the shape of the frame (1:1, 16:9, 3:2 ...); **Size** is the long side in pixels for every view.
- The views are straight-lined (rectilinear), so a wide lens stretches the edges, as a real one does.

### Quality
Pixels are read with a bicubic kernel, wrapped across the panorama's edge and over the poles, and each pixel averages several samples where it covers many panorama pixels, so a wide view of a big panorama has no jagged lines. A view that asks for more pixels per degree than the panorama holds still runs, but one warning names the views that will look soft: use a bigger panorama, a smaller Size or a wider lens.

A view is read with up to 8 x 8 samples a pixel, and fewer when the view is so big that its samples would pass 64 million (a 4096 x 2731 view is read 2 x 2, a 2048 x 1366 one 4 x 4): a very big view stays a matter of seconds, and a Cancel stops it between rows. The panorama is read as it is stored (8-bit, 16-bit or float), not copied to floats, and each view is kept as a 16-bit picture as soon as it is made.
