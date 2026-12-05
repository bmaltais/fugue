### Wiring
Its **model** goes to **Text Encode**, **Sampler** and **VAE Encode**.

### Which fields to fill
Most models need the **Diffusion model**, a **Text encoder** and a **VAE**. The other fields are for particular families; each says which, and stays empty otherwise.

### Pitfalls
- A **Checkpoint** brings its own text encoders and VAE: leave **Text encoder** and **VAE** empty with it.
- For a missing model file with a known source, Get ready offers the download.
