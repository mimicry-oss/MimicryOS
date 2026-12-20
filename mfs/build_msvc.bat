@echo off
rem 本机 MSVC 构建 MFS 规范形态（cl /Za C89 → PE → 提取 .text）
rem .rdata 合并进 .text（字面量必须随镜像装载）；mfs_main 排到 .text 最前
setlocal
set "VCVARS=D:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || (echo vcvars failed & exit /b 1)
cd /d "%~dp0"
del /q *.obj mfs.exe mfs.bin 2>nul
cl /c /nologo /utf-8 /Za /kernel /GS- /Gs9999999 /Zl /O1 /Gy mfs_win.c mfs_base.c mfs_tree.c mfs_ops.c mfs_log.c mfs_compact.c mfs_ipc.c mfs_mkmfs.c || exit /b 2
link /nologo /FIXED /BASE:0x400000 /ENTRY:mfs_main /SUBSYSTEM:NATIVE /NODEFAULTLIB /MERGE:.rdata=.text /MAP:mfs.map /OUT:mfs.exe mfs_win.obj mfs_base.obj mfs_tree.obj mfs_ops.obj mfs_log.obj mfs_compact.obj mfs_ipc.obj mfs_mkmfs.obj || exit /b 3
python extract_text.py mfs.exe mfs.bin || exit /b 4
for %%F in (mfs.bin) do echo mfs.bin bytes=%%~zF
endlocal
