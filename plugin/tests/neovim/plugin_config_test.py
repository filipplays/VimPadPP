"""Check the backend's actual plugin-config loader using headless Neovim.

Generated files stay in a system temporary directory.
"""

import argparse
import pathlib
import re
import subprocess
import tempfile


def main():
    oParser = argparse.ArgumentParser(description=__doc__)
    oParser.add_argument("--nvim", default="nvim")
    oArgs = oParser.parse_args()
    pPlugin = pathlib.Path(__file__).resolve().parents[2]
    sSource = (pPlugin / "src/backends/neovim/neovim_backend.cpp").read_text()
    oMatch = re.search(r'PluginConfigLua\[\]\s*=\s*R"lua\((.*?)\)lua"', sSource, re.S)
    if oMatch is None:
        raise RuntimeError("Could not find the backend's plugin-config loader")
    sLua = "local fLoad = assert(loadstring([====[" + oMatch.group(1) + "]====]))\n" + r'''
local sPath = vim.fn.getcwd() .. '/vimpad.lua'
local function check(sConfig, bValid, nKeys)
  if sConfig then
    vim.fn.writefile({sConfig}, sPath)
  else
    vim.fn.delete(sPath)
  end
  local aResult = fLoad(sPath)
  assert(type(aResult) == 'table' and #aResult == 3 and type(aResult[3]) == "boolean")
  assert((aResult[1] == '') == bValid, vim.inspect(aResult))
  assert(type(aResult[2]) == 'table')
  if bValid then assert(#aResult[2] == nKeys) end
  -- Empty lists must also survive the actual RPC wire representation.
  local aDecoded = vim.mpack.decode(vim.mpack.encode(aResult))
  assert(type(aDecoded[2]) == 'table')
  return aResult[2]
end
check(nil, true, 0)
check('return {}', true, 0)
check('return {passthrough_keys = {}}', true, 0)
local aKeys = check('return {passthrough_keys = {"<C-s>", "<C-Tab>", "<C-S-Tab>"}}', true, 3)
assert(aKeys[1] == '<C-s>' and aKeys[2] == '<C-Tab>' and aKeys[3] == '<C-S-Tab>')
check('return {passthrough_keys = {"<F5>"}}', true, 1) -- Refresh replaces the old list.
check(nil, true, 0) -- Removing the file restores the defaults.
check('return nil', false)
check('return "bad"', false)
check('this is not Lua', false)
check('error("config failure")', false)
check('return {unknown_setting = true}', false)
local aEvents = {}
vim.rpcnotify = function(nChannel, sMethod, ...)
  assert(nChannel == 1 and sMethod == 'vimpad_yank')
  table.insert(aEvents, {...})
end
local function resetYank()
  vim.api.nvim_clear_autocmds({event = 'TextYankPost', buffer = 0})
end
vim.api.nvim_buf_set_lines(0, 0, -1, true, {'one', '', 'two', 'three'})
vim.api.nvim_win_set_cursor(0, {1, 0})
check('return {yank_highlight = false}', true, 0)
vim.cmd('normal! yy')
assert(#aEvents == 0)
check('return {yank_highlight = true}', true, 0)
vim.cmd('normal! 2yy')
assert(vim.deep_equal(aEvents[1], {vim.api.nvim_get_current_buf(), vim.b.changedtick, 1, 2, 150, 0x5AFFD166, 0, -1, -1, 0}))
resetYank()
check('return {yank_highlight = {color = "#ffDD00", timeout_ms = 220}, passthrough_keys = {"<C-s>"}}', true, 1)
vim.cmd('normal! Vjjy')
assert(vim.deep_equal(aEvents[2], {vim.api.nvim_get_current_buf(), vim.b.changedtick, 1, 3, 220, 0x5AffDD00, 0, -1, -1, 0}))
vim.cmd('normal! dd')
vim.fn.setreg('a', 'yy')
vim.cmd('normal! @a')
assert(#aEvents == 2, vim.inspect(aEvents))
vim.api.nvim_buf_set_lines(0, 0, -1, true, {'one two', 'café here', 'last'})
local function checkRange(sKeys, nFirst, nLast, nStart, nEnd, nBlock)
  aEvents = {}
  vim.cmd('normal! gg0' .. sKeys)
  assert(vim.deep_equal(aEvents[1], {vim.api.nvim_get_current_buf(), vim.b.changedtick,
    nFirst, nLast, 220, 0x5AffDD00, 0, nStart, nEnd, nBlock or 0}), vim.inspect(aEvents))
end
checkRange('yw', 1, 1, 0, 4)
checkRange('ye', 1, 1, 0, 3)
checkRange('wy$', 1, 1, 4, 7)
checkRange('jye', 2, 2, 0, 5)
checkRange('lvjy', 1, 2, 1, 2)
checkRange(string.char(22) .. 'jly', 1, 2, 0, 2, 1)
checkRange('yG', 1, 3, -1, -1)
resetYank()
for _, sAlpha in ipairs({'00', '80', 'ff'}) do
  check('return {yank_highlight = {color = "#123456' .. sAlpha .. '"}}', true, 0)
  aEvents = {}
  vim.cmd('normal! yy')
  assert(aEvents[1][6] == tonumber(sAlpha .. '123456', 16))
  resetYank()
end
for _, sInvalid in ipairs({'{color="#1234567"}','{color="#123456zz"}','{color="#123456789"}',
                            '42','{duration=1}','{color="red"}','{color=false}','{timeout_ms=0}',
                            '{timeout_ms=0.1}','{timeout_ms=60001}'}) do
  check('return {yank_highlight = ' .. sInvalid .. '}', false)
end
check('return {passthrough_keys = false}', false)
check('return {passthrough_keys = "<C-s>"}', false)
check('return {passthrough_keys = {42}}', false)
check('return {passthrough_keys = {key = "<C-s>"}}', false)
check('return {passthrough_keys = {[2] = "<C-s>"}}', false)
check('return {passthrough_keys = {[0] = "<C-s>"}}', false)
check('return {passthrough_keys = {[1.5] = "<C-s>"}}', false)
vim.fn.delete(sPath)
vim.fn.mkdir(sPath)
assert(fLoad(sPath)[1] ~= '') -- An unreadable file must not silently use defaults.
print('Plugin configuration checks passed')
'''
    with tempfile.TemporaryDirectory(prefix="vimpad-config-") as sTemporary:
        pScript = pathlib.Path(sTemporary) / "check.lua"
        pScript.write_text(sLua)
        subprocess.run(
            [oArgs.nvim, "--headless", "-u", "NONE", "-i", "NONE", "-n",
             "-c", "lua local ok, err = pcall(dofile, 'check.lua'); "
             "if not ok then print(err); vim.cmd('cquit 1') end", "-c", "qa!"],
            cwd=sTemporary, check=True,
        )


if __name__ == "__main__":
    main()
