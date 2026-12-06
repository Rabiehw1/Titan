@echo off
rem Compares the Direct3D 12 renderer with the software renderer on Golden Axe The Duel
rem and Herc's Adventures (titan-rcompare). Put this folder in Arcadia's folder, next to Roms.
rem Results go to the results folder: report.txt per game, and pictures of differing frames.
cd /d "%~dp0"
set "ROMS=%~dp0..\Roms\Sega Saturn"
if not exist results mkdir results
if exist results\done.txt del results\done.txt
echo Golden Axe The Duel...
titan-rcompare.exe --ipl titan-ipl.bin --disc "%ROMS%\Golden Axe The Duel\Golden Axe The Duel (Saturn) (U)\Golden Axe - The Duel (U).cue" --frames 4000 --input 900:S:6,1000:S:6,1100:S:6 --out results\golden-axe > results\golden-axe.log 2>&1
echo Golden Axe The Duel, see-through meshes on...
titan-rcompare.exe --ipl titan-ipl.bin --disc "%ROMS%\Golden Axe The Duel\Golden Axe The Duel (Saturn) (U)\Golden Axe - The Duel (U).cue" --frames 4000 --input 900:S:6,1000:S:6,1100:S:6 --mesh 1 --out results\golden-axe-mesh > results\golden-axe-mesh.log 2>&1
echo Herc's Adventures...
titan-rcompare.exe --ipl titan-ipl.bin --disc "%ROMS%\Hercs Adventures (USA) (RE).chd" --frames 5200 --input 2500:S:6,3000:S:6,3400:S:6,3800:S:6,4200:S:6,4600:S:6 --out results\hercs > results\hercs.log 2>&1
echo done > results\done.txt
echo Finished. The results are in the results folder.
