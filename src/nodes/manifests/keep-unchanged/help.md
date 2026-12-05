### When to use
After an edit model, to keep the original pixels everywhere the edit did not change them.

### Wiring
The picture the edit was made from into **original**, the edit into **edited**. It is **Align to Original**, **Change Mask** and **Composite Masked** as one group.

### Pitfalls
- The edit must show the same framing. A resized edit is fine, a cropped or padded one lands in the wrong place.
- Check the **preview** output: red is what is taken from the edit. Raise **change_threshold** if too much is red, lower it if the change is missing.
