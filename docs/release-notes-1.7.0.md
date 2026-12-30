## New

- **Hide stutters**: the game now works a little ahead of the screen. When one frame takes long, for example because the game saves, the finished ones cover for it and the picture keeps moving. On my Steam Deck, a tour of 17 kingdoms showed two late pictures in all, not counting the first 12 seconds after each arrival. Not every hitch is gone: arriving in a kingdom can still stutter for a moment. On my Windows PC, 8 of 8 runs through New Donk City had no late picture after the first second; with 1.6.0 it was 6 of 8. The price is a little delay: a button shows 1/60 of a second later, up to three times that for a few seconds after a load. It's on by default; Performance > Hide stutters turns it off.
- **Shadows on walls**: on the Switch, the shadow under Mario also runs down the wall below him as a dark strip when he stands at an edge or hangs from it. Now it stays on the ground. Graphics > Shadows on walls > Switch brings the original look back.
- **Recordings** (#378): record what you play with F6 and replay it with F7. A replay tells you the average FPS and the longest frame, which makes it easy to compare two settings. Thanks to @FunnyMonkey12 for this one.
- **Controllers without Steam Input** (#261, #262): an option in Controls, off by default. Started from Steam, the game then reads your controllers itself, with gyro and haptics. I don't have the new Steam Controller, so please tell me how it goes.
- **Own saves for mods** (#312): in System > Save files, off by default. A modded game then never touches your normal saves.
- **Characters fade near the camera** (#372): can now be turned off in Graphics.
- **.nup files** (#324): setup takes your own extracted game packed in one file, no keys needed.
- **RecompLauncher** (#311, #379): Play opens the game directly, or the settings page first if you set `play_shows_page`. Thanks to @Xarishark for the first half.
- **FSR 4 on Linux** (#389), for people who bring their own library: see `ODYSSEY_FSR4_LIB`. Thanks to @the-cashman for this one.
- **VRR pacing on Linux** (#392): in Performance, off by default, for 120 FPS on a G-Sync or FreeSync screen. Thanks to @the-cashman for this one.

## Fixed

- **A crash while the game starts**, on Windows with an NVIDIA card: two parts of the port could talk to the graphics card at the same moment.
- **Stutter while playing**: textures are now loaded ahead only in the time a frame has left.
- **Light changes** (#376), like on the power line into New Donk City, no longer slow the game down for several frames. Thanks to @FunnyMonkey12 for this one.
- **Title screen above 60 FPS on 1.4.1** (#375) and **Distant animation on 1.4.1** (#374): both now work there. Thanks to @FunnyMonkey12 for both.
- **Stick speed above 100%** (#377) now also turns the camera faster with the stick all the way over. Thanks to @FunnyMonkey12 for this one.
- **Steam Deck motion controls** (#386) work even if your Steam Input layout doesn't use the gyro. Thanks to @crann-darach for this one.
- **Bloom quality High** (#387): no more square halos around small bright specks. Thanks to @the-cashman for this one.
- **HDR with the FPS counter** (#390): the picture is drawn once instead of twice, and screenshots are saved. Thanks to @the-cashman for this one.
- **Above 60 FPS** (#391): a little less work for the processor. Thanks to @the-cashman for this one.
- **3D with DLSS, FSR and XeSS** (#366): each eye now has its own history.
- **FSR frame generation** (#370): the HUD stands still.

After the update, the game prepares its shaders once more.
