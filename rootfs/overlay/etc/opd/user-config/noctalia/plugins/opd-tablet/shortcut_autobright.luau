-- OPD2407: ambient-light auto brightness toggle.
local enabled = false

local function render()
  shortcut.setLabel("自动亮度")
  shortcut.setIcon("brightness")
  shortcut.setActive(enabled)
  shortcut.setEnabled(true)
end

local function applyStatus(st)
  if type(st) ~= "table" then
    return
  end
  enabled = st.autobright == true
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
  local sub = enabled and "off" or "on"
  noctalia.runAsync({ "opd-tabletctl", "autobright", sub }, function()
    fetch()
  end)
end

render()
fetch()
