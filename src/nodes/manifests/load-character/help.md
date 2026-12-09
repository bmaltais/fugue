### When to use
Start a workflow from a character kept with **Save Character**: pick its name, and the splat comes out with the camera it was saved with, so the view on the node, Render Splat and Straighten Splat work on it at once.

### The outputs
**Photo** and **Matte** are what was saved beside the splat; a character saved without them gives empty outputs, not an error. **Notes** is the text saved with it.

### The views
**Views** are the training views added to this character with **Add View**: the enabled ones, with their transparency, in the order of the list. **Views JSON** is the same views as text, one entry per picture in the same order: its camera, window, weight and bottom fade. Both are empty (`[]`) when the character has no views. A list or a picture that cannot be read stops the node and names the file.

### Pitfalls
- The list shows the characters in Documents/Fugue/characters when it opens. A name typed by hand or set by a link that is not there stops the node with the names that are.
- The splat is the file as saved. Straighten Splat or Object to 3D change a copy, never the saved character.
