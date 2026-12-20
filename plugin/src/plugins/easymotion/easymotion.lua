local api = vim.api
local function jump(nDirection)
  if api.nvim_get_mode().mode ~= 'n' then return end
  local nBuffer = api.nvim_get_current_buf()
  local nTick = api.nvim_buf_get_changedtick(nBuffer)
  local aStart = api.nvim_win_get_cursor(0)
  local nToken = vim.rpcrequest(1, 'vimpad_jump_begin', nDirection, nBuffer, nTick, aStart[1], aStart[2])
  if not nToken then return end

  local function choose()
    while true do
      local sKey = vim.fn.getcharstr()
      local aTarget = vim.rpcrequest(1, 'vimpad_jump_key', nToken, sKey)
      if not aTarget then return end
      if #aTarget > 0 then
        if api.nvim_get_current_buf() == nBuffer and api.nvim_buf_get_changedtick(nBuffer) == nTick
            and vim.deep_equal(api.nvim_win_get_cursor(0), aStart) then
          api.nvim_win_set_cursor(0, aTarget)
        end
        return
      end
    end
  end

  local bOk, sError = pcall(choose)
  vim.rpcnotify(1, 'vimpad_jump_clear', nToken)
  if not bOk and not tostring(sError):find('Interrupt', 1, true) then error(sError) end
end

return {
  down = function() jump(1) end,
  up = function() jump(-1) end,
}
