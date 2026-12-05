### When to use
Turn a short description into a prompt written the way a skill says, for example for one model family. For a free instruction of your own, use **Text Generate**.

### Wiring
The **Prompt** output into **Text Encode**'s prompt. Link pictures into **pictures** and call them Picture 1, Picture 2 in the description.

### Pitfalls
- With pictures, the model must take images.
- A skill's text goes to the model; nothing in it is run.
- A model that is not on this computer (a hosted service, a paired host or one on your network) receives the skill's text, your description and your pictures.
