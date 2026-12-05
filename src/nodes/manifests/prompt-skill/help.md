### When to use
Turn a short description into a prompt written the way a skill says, for example for one model family. For a free instruction of your own, use **Text Generate**.

### Wiring
The **text** output into **Text Encode**'s prompt. Link pictures into **pictures** and call them Picture 1, Picture 2 in the description.

### Pitfalls
- With pictures, the model must take images.
- A skill's text goes to the model; nothing in it is run.
- A skill sent to a hosted text model leaves this computer with your description and pictures.
