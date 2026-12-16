-- OPD2407: on-screen keyboard toggle.
local visible = false

local function render()
  shortcut.setLabel("屏幕键盘")
  shortcut.setIcon("keyboard")
  shortcut.setActive(visible)
  shortcut.setEnabled(true)
end

local function applyStatus(st)
  if type(st) ~= "table" then
    return
  end
  visible = st.osk == true
  render()
end

noctalia.state.watch("tablet_status", applyStatus)

local function fetch()
  noctalia.runAsync({ "opd-tabletctl", "status" }, function(res)
    if res ~= nil and res.exitCode == 0 then
      local st = noctalia.json.decode(res.stdout)
      if type(st) == "table" then
        noctalia.state.set("tablet_status", st)
        applyStatus(st)
      end
    end
  end)
end

function onClick()
  local sub = visible and "hide" or "show"
  noctalia.runAsync({ "opd-tabletctl", "osk", sub }, function()
    fetch()
  end)
end

render()
fetch()
