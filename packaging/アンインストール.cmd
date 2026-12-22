@echo off
rem cmd misreads this file (UTF-8) if it was started in another code page, so switch first and run it again in a new cmd.
set "HKPITCH_SELF=%~f0"
if not "%~1"=="utf8" (chcp 65001 >nul & "%SystemRoot%\System32\cmd.exe" /d /c call "%%HKPITCH_SELF%%" utf8 & call exit /b %%errorlevel%%)
setlocal
title HKPitch のアンインストール

set "DEST=%ProgramData%\obs-studio\plugins\HKPitch"
if defined HKPITCH_TEST_DEST set "DEST=%HKPITCH_TEST_DEST%"

echo.
echo   HKPitch を OBS から取りのぞきます。
echo.

if not exist "%DEST%" goto not_installed

if defined HKPITCH_TEST_DEST goto remove
"%SystemRoot%\System32\tasklist.exe" /FI "IMAGENAME eq obs64.exe" 2>nul | "%SystemRoot%\System32\find.exe" /I "obs64.exe" >nul
if not errorlevel 1 goto obs_running

:remove
rem 使われている最中だと名前を変えられない。そのときは何も消さずにやめる（一部だけ消えるのを防ぐ）
if exist "%DEST%.old" rmdir /s /q "%DEST%.old" 2>nul
move "%DEST%" "%DEST%.old" >nul 2>nul
if exist "%DEST%" goto remove_failed
rmdir /s /q "%DEST%.old" 2>nul
echo   取りのぞきました。
echo   OBS のシーンに付けていた HKPitch のフィルタは、OBS 側で削除してください。
echo.
set "CODE=0"
goto finish

:not_installed
echo   HKPitch は入っていませんでした。
echo.
set "CODE=0"
goto finish

:obs_running
echo   [!] OBS が起動しています。OBS を終了してから、もう一度ダブルクリックしてください。
echo.
set "CODE=2"
goto finish

:remove_failed
echo   [!] 取りのぞけませんでした。OBS など、HKPitch を使っているソフトをすべて終了してください。
echo       それでもだめなときは、右クリックして「管理者として実行」を試してください。
echo       場所："%DEST%"
echo.
set "CODE=3"
goto finish

:finish
if not defined HKPITCH_TEST_DEST pause
exit /b %CODE%
