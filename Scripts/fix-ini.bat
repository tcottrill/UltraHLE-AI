@echo off
rem Puts the Japanese (Shift-JIS) section names back in Build\ULTRA.INI after
rem an editor saved the file as UTF-8. See fix_ini.py.
python "%~dp0fix_ini.py" %*
pause
