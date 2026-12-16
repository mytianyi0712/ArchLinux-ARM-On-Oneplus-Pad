-- OPD2407 tablet control panel shortcut; also refreshes shared status for the
-- other tablet shortcuts so they track changes made outside Noctalia
-- (bottom-edge swipe, rotation daemon, hardware keys).
shortcut.setLabel("平板控制")
shortcut.setIcon("device-tablet")
shortcut.setActive(false)
shortcut.setEnabled(true)

local function fetch()
  noctalia.runAsync({ "opd-tabletctl", "status" }, function(res)
    if res ~= nil and res.exitCode == 0 then
      local st = noctalia.json.decode(res.stdout)
      if type(st) == "table" then
        noctalia.state.set("tablet_status", st)
      end
    end
  end)
end

function update()
  fetch()
end

noctalia.setUpdateInterval(2000)

function onClick()
  noctalia.togglePanel("opd/tablet:tablet")
end

fetch()
