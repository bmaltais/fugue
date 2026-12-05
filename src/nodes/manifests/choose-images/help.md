### When to use
Make several drafts, then continue with only the ones you like: link a **Sampler** with **Count** above 1 through **VAE Decode** into **images**.

### Pitfalls
- **Mode** Always pause (the default) stops every run here until you press Continue. **Keep last pick** passes your earlier picks on without stopping while they are still among the pictures.
- One pick goes on as one picture, several as a list.
- From the command line, where the node would stop, the run fails with `needs_person`. `--continue-pauses` passes every picture on.
