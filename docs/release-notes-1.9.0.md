## New

- **PCs short of memory**: when little RAM is left, the game stops loading shaders ahead, and a short note tells you. Several stutter and crash reports came from PCs that had run out of memory (#332, #373, #393). It saves some memory, but closing other programs still helps the most.
- **Less work in busy places**: the game now gets real answers when it asks what is hidden behind buildings. New Donk City ran about 7% faster on the PC it was measured on. Thanks to @FunnyMonkey12 for this one.
- **Shadow distance High and Very high** now really show the far shadows and keep the ones near Mario sharp. This costs more graphics memory than before. Thanks to @FunnyMonkey12 for this one.
- **German** for the settings menu. Thanks to @FunnyMonkey12 for this one.
- **HD rumble on a Switch Pro Controller** (#398): an experimental option in Controls, off by default. I don't have that controller here, so please tell me how it goes.
- **amiibo** (#402): a figure changed in settings.ini is picked up while the game runs.

## Fixed

- **A crash in the ending above 60 FPS** (#358, #410): one extra picture could be drawn in a scene that can't handle it.
- **A crash when changing the upscaler or VSync with FSR frame generation on** (#297). The FPS counter now also shows the generated frames.
- **Characters near the camera** (#372): with the fade turned off, they no longer vanish in one step.
- **Swap A and B in menus** (#397) now also holds in shops.
- **Settings menu**: holding X or Square and pressing a key no longer stops the game (#383).
- **Mods with a program of their own** that can't run here are left out instead of crashing the game (#306).
- **Object motion on AMD** (#403): if the graphics driver crashes on a shader, the next start leaves that one out. The cause itself is still open.
- **After a pipe, door or load on 1.4.1**, the game is back at your frame rate about two seconds sooner. Thanks to @FunnyMonkey12 for this one.
- **Flicker above 60 FPS** on the power lines and the binoculars. Thanks to @FunnyMonkey12 for this one.
- **Draw distance**: citizens, power lines and traffic lights no longer turn invisible at the Switch's distance. Thanks to @FunnyMonkey12 for this one.
- **Kingdom map** (#146): one font at every zoom. Thanks to @FunnyMonkey12 for this one.
- **Bloom quality High** (#387): round halos instead of square ones. Thanks to @the-cashman for this one.
- **Multithreaded rendering**: a missing step that could hand unfinished work to the graphics card. Thanks to @the-cashman for this one.
- **Own saves for mods** are now real copies, never linked to your normal saves. Thanks to @Xarishark for this one.
- **RecompLauncher**: after this update, later ones no longer copy the whole game again. Thanks to @Xarishark for this one.

After the update, the game prepares its shaders once more.
