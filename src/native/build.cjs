const fs = require('node:fs');
const path = require('node:path');
const { execFileSync } = require('node:child_process');
function buildHandoffBroker() {
  if (process.platform !== 'win32' || process.arch !== 'x64') throw new Error('The handoff addon requires Windows x64.');
  const output = path.join(__dirname, 'bin');
  const source = path.join(__dirname, 'handoff-broker.cpp');
  const addon = path.join(output, 'qrazy-handoff.node');
  const inputs = [source, __filename, ...['handoff_broker.h','handoff_receiver.h','handoff_image.h','handoff_pipe.h'].map(name => path.join(__dirname,'../sdlcef/windows',name))];
  if (fs.existsSync(addon) && fs.statSync(addon).mtimeMs >= Math.max(...inputs.map(file => fs.statSync(file).mtimeMs))) return addon;
  const vswhere = path.join(process.env['ProgramFiles(x86)'] || 'C:\Program Files (x86)', 'Microsoft Visual Studio/Installer/vswhere.exe');
  let installation;
  try { installation = execFileSync(vswhere, ['-latest', '-products', '*', '-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath'], { encoding: 'utf8', windowsHide: true }).trim(); } catch {}
  if (!installation) throw new Error('Install Microsoft Visual Studio Build Tools with Desktop development with C++ and a Windows SDK, then rerun.');
  const setup = path.join(installation, 'VC/Auxiliary/Build/vcvars64.bat');
  fs.mkdirSync(output, { recursive: true });
  const batch = path.join(output, 'compile.cmd');
  fs.writeFileSync(batch, `@echo off
call "${setup}" >nul
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /EHsc /O2 /MT /W4 /LD "${source}" /Fo"${path.join(output, 'handoff-broker.cpp.obj')}" /Fe"${addon}" /link user32.lib
`);
  execFileSync(process.env.ComSpec || 'cmd.exe', ['/d', '/c', '.\\compile.cmd'], { cwd: output, stdio: 'inherit', windowsHide: true });
  return addon;
}
module.exports = { buildHandoffBroker };
if (require.main === module) buildHandoffBroker();
