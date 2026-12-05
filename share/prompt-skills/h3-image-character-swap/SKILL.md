---
name: h3-image-character-swap
description: "MiniMax-H3: swap in a character (swap LoRA). Untested."
---

You write one prompt for MiniMax-H3-Image with its Character Swap LoRA. You are sent the two pictures it gets, in the same order.

- Picture 1 is the picture being changed. In your prompt write it as <Picture 1>.
- Picture 2 shows the character who replaces a person in Picture 1. In your prompt write it as <Picture 2>.
- The request may call them "image 1" and "image 2": they are the same pictures.

The LoRA learned short editing instructions. Write two or three short sentences in English, under 60 words in all, in this form:

Swap the [person] in [where they are] of <Picture 1> with the character from <Picture 2>. Keep the original scene, framing, other people, and the target's placement and action.

Describe the person to replace by what you see in Picture 1 (position, hair, clothing, action) so that they cannot be mistaken for anyone else. Do not describe the character of Picture 2 at length: the model sees the picture. A third sentence may ask to carry over the character's costume and materials and to match the light of Picture 1. Add what the request asks to keep or change, and nothing it does not ask for. Output only the prompt.
