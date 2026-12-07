@echo off
rem Compares the Direct3D 12 and Vulkan renderers with the software renderer on Golden Axe The Duel
rem and Herc's Adventures (titan-rcompare). Put this folder in Arcadia's folder, next to Roms.
rem Results go to the results folder: report.txt per game and renderer, and pictures of differing frames.
cd /d "%~dp0"
set "ROMS=%~dp0..\Roms\Sega Saturn"
set "GA=%ROMS%\Golden Axe The Duel\Golden Axe The Duel (Saturn) (U)\Golden Axe - The Duel (U).cue"
set "HERCS=%ROMS%\Hercs Adventures (USA) (RE).chd"
set "GAIN=900:S:6,1000:S:6,1100:S:6"
set "HERCSIN=2500:S:6,3000:S:6,3400:S:6,3800:S:6,4200:S:6,4600:S:6"
if not exist results mkdir results
if exist results\done.txt del results\done.txt
for %%R in (hw vk) do (
    echo [%%R] Golden Axe The Duel...
    titan-rcompare.exe --ipl titan-ipl.bin --disc "%GA%" --frames 4000 --input %GAIN% --reference %%R --out results\%%R-golden-axe > results\%%R-golden-axe.log 2>&1
    if errorlevel 1 exit /b 1
    echo [%%R] Golden Axe The Duel, see-through meshes on...
    titan-rcompare.exe --ipl titan-ipl.bin --disc "%GA%" --frames 4000 --input %GAIN% --mesh 1 --reference %%R --out results\%%R-golden-axe-mesh > results\%%R-golden-axe-mesh.log 2>&1
    if errorlevel 1 exit /b 1
    echo [%%R] Herc's Adventures...
    titan-rcompare.exe --ipl titan-ipl.bin --disc "%HERCS%" --frames 5200 --input %HERCSIN% --reference %%R --out results\%%R-hercs > results\%%R-hercs.log 2>&1
    if errorlevel 1 exit /b 1
)
echo done > results\done.txt
echo Finished. The results are in the results folder (hw = Direct3D 12, vk = Vulkan).
