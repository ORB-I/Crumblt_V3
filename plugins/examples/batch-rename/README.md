# Batch Rename

A write example. It declares `studio_ui`, `studio_scene_read` and
`studio_scene_write`.

- Enter a prefix and press **Rename children** to rename every direct child of
  `Workspace` to `<prefix><old name>`.
- All renames run inside `studio.BeginUndo(label)` / `studio.EndUndo()`, so one
  **Ctrl+Z** (or `plugins undo`) reverts the entire batch in a single step.
- Names are read with `child.Name` (a string) and written through the
  component proxy `child:GetComponent("Name").Value`.
- If the callback errors, the host rolls the transaction back; during Play Mode
  the write is rejected with an error and nothing changes.

## Try it

1. `plugins install plugins/examples/batch-rename`
2. `plugins enable batch-rename` and accept the consent prompt.
3. Open the **Batch Rename** dock, enter `Test_` and press **Rename children**.
4. Press Ctrl+Z once to restore every name; `plugins notifications` shows the
   result message.
