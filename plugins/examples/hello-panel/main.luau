-- Hello Panel: a minimal Studio plugin panel.
-- Needs: studio_ui (panels, notifications, logs).

local lastName = ""

local panel
panel = studio.CreatePanel({
    title = "Hello Panel",
    dock = "right",
    content = {
        type = "Column",
        id = "root",
        children = {
            {
                type = "Label",
                id = "greeting",
                text = "Type your name and press Greet.",
            },
            {
                type = "TextInput",
                id = "name_input",
                value = "",
                placeholder = "Your name",
                on_change = function(ev)
                    lastName = tostring(ev.value or "")
                end,
            },
            {
                type = "Button",
                id = "greet_btn",
                text = "Greet",
                on_click = function(ev)
                    local who = lastName
                    if who == "" then
                        panel:Update("greeting", { text = "Hello, stranger!" })
                        studio.Notify("Hello Panel: no name entered", "info")
                    else
                        panel:Update("greeting", { text = "Hello, " .. who .. "!" })
                        studio.Notify("Hello, " .. who .. "!", "info")
                        studio.Log("greeted " .. who)
                    end

                    -- Updating the panel rebuilds its widgets, so write the
                    -- typed value back to keep it visible in the input.
                    panel:Update("name_input", { value = who })
                end,
            },
        },
    },
})

studio.Log("Hello Panel ready")
