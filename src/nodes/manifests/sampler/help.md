### Wiring
- Text to picture: **Load Models** into **model**, **Text Encode** into **conditioning**, **Empty Latent** into **latent**, then **VAE Decode** on the output.
- Picture to picture: **Load Image** into **VAE Encode**, and that into **latent**. **Denoise** sets how far to move from the picture.
- Redraw one part: also link a mask into **VAE Encode**. Only the white part is redrawn.

### Pitfalls
- **Denoise** does nothing to an **Empty Latent**: it always starts from noise.
- **Guidance** is 1 for distilled models (Z-Image Turbo, FLUX.2 Klein), and the negative prompt is then skipped. SDXL and SD 1.5 want about 5 to 8.
- **Distilled guidance** (advanced) is the value FLUX.1 Dev and its edit variants take as an input, 3.5 unless set. It is not **Guidance**, which stays 1 for FLUX.1.
- Raising **Count** makes only the new latents, at **Seed** + 1, + 2 and so on.
