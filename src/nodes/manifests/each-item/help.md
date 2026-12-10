### When to use
A node that takes a list of pictures or prompts (Edit Image's pictures, Text Encode's references, Image Grid's pictures) normally gets all of them in one run. Link a list through **Each item** into it and the node runs once for every item instead, each run with that one item. What it makes is a list again: one result per item.

Example, a per-shot edit: **360 View** makes four framed shots. Link its views into **Each item**, and Each item into the reference of a FLUX.2 Klein edit. The edit runs four times, each with one shot as its reference, and gives four edited pictures. Without Each item, all four shots reach one edit as references and every result is the first shot.

### Pitfalls
- It acts on the node it is linked to and no further: the node after that sees an ordinary list. Link Each item straight into the node that should run per item.
- On an input with several links, only the links from Each item run per item. A picture linked beside it goes to every run (the canvas row says "each item" on the marked one). Zero items means the node does not run.
- A Pause, Choose Images or Video Frame set to Pick by hand keeps one answer for the whole run, so Each item cannot feed it: put it before Each item.
- Items are matched by position with any other list linked into the same node; lists of different lengths fail with `list_length_mismatch`.
- A node that chooses one side for the whole run (If/Else Switch) cannot run once per item: linking Each item into it is `list_not_mapped`.
- A single picture is a list of one: the node runs once, as it would without Each item.
- A node makes at most 256 runs.
