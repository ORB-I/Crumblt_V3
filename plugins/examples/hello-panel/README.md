# Hello Panel

A minimal panel plugin that only declares `studio_ui`.

- Shows a text input and a **Greet** button in a right-hand dock.
- The button reads the last value from the input, updates the greeting label
  with `panel:Update(id, props)`, posts a notification and writes a plugin log
  line.
- `on_change` stores the typed value in plugin state; the input's `value` prop
  is written back when the panel updates so the text stays visible.

## Try it

1. `plugins install plugins/examples/hello-panel`
2. `plugins enable hello-panel` and accept the `studio_ui` consent prompt.
3. Open the **Hello Panel** dock, type a name and press **Greet**.
4. `plugins logs hello-panel` shows the log line; `plugins disable hello-panel`
   unloads the panel.
