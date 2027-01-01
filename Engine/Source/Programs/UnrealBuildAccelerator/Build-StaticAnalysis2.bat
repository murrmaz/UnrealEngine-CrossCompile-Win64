@echo off
REM Copyright Epic Games, Inc. All Rights Reserved.
REM Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

setlocal

set config=Development

if "%~1"=="" goto blank

set config=%1

:blank

for %%I in ("%~dp0..\..\..\..") do set EngineRoot=%%~fI
set ProjectArgument=
if exist "%EngineRoot%\Engine\Build\BatchFiles\RunUBT.bat" goto foundengine
if not defined UBA_ENGINE_ROOT (
	echo UBA_ENGINE_ROOT must be set to the directory that contains Engine\
	exit /b 1
)
set EngineRoot=%UBA_ENGINE_ROOT%
set ProjectArgument=-Project="%~dp0Uba.uproject"
if not exist "%EngineRoot%\Engine\Build\BatchFiles\RunUBT.bat" (
	echo "%EngineRoot%\Engine\Build\BatchFiles\RunUBT.bat" not found
	exit /b 1
)
:foundengine

echo.
echo === Building Targets ===
call "%EngineRoot%\Engine\Build\BatchFiles\RunUBT.bat" %ProjectArgument% -NoUba -NoUbaLocal -NoPCH -DisableUnity -AllModules -NoLink -NoVFS -WarningsAsErrors -IncludeHeaders -StaticAnalyzer=VisualCpp ^
	-Target="UbaAgent Win64 %config%" ^
	-Target="UbaCli Win64 %config%" ^
	-Target="UbaDetours Win64 %config%" ^
	-Target="UbaHost Win64 %config%" ^
	-Target="UbaVisualizer Win64 %config%" ^
	-Target="UbaCacheService Win64 %config%" ^
	-Target="UbaObjTool Win64 %config%" ^
	-Target="UbaTest Win64 %config%"

if %ERRORLEVEL% NEQ 0 exit /b %ERRORLEVEL%

endlocal

exit /b 0
