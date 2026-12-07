# Changelog

## v1.03 (7 December 2026)

### New

- **Race rewind.** Made a mistake? Pause, then wind the race back up to 10 seconds and carry on from there. Each press of **L1** (or **R** on the keyboard) goes back a second, **R1** (or **F**) goes forward again, and unpausing carries on from there. The picture moves as you wind and the race clock goes back with it.
- **Daily Spin.** A prize wheel on the Home page, once a day: credits or one of two cars that change every day. Prizes unlock with the distance you drive that day (1, 10, 50, 100, 150 and 200 km), and **Bank km** carries today's distance over to tomorrow instead of spinning.
- **Login bonus.** The online game's bonus for playing on consecutive days now works offline: prize money goes from 110% up to 250%.
- **Garage, in the style of the GT4 launcher.** Tabs for **My garage**, **Compare**, **Car Dealers** (buy any car in the game) and **GT Mode prizes** (what each event pays and which cars you have won).
- **Car pictures and weight balance in the Garage.** The pictures are made on your PC from your own game files the first time you open the Garage (a few seconds). Each car also shows its front : rear weight balance.
- **Phone dashboard: its own tab and a layout editor.** HUD > **Phone** shows the QR code for your phone and lets you pick which gauges it shows, move them and resize them. The phone's screen stays awake while the dashboard is open.
- **Cheats page as cards, behind a cheat code.** Cheats start locked: enter a classic cheat code on the Cheats page, with the keyboard or a pad, to open them. **Any first car** and **Login bonus** are always open.

### Better

- **Triple screens.** The three pictures now join up without a line between them, race TV cameras fill the side screens, and the default picture sizes for Triple and Panorama hold 60 fps on a wider range of PCs.
- **Cars you add are complete.** A car added from the Daily Spin or the Car Dealers comes with its own stock parts and shows its real maker, country and power in the game's car list.

### Fixes

- The launcher's HUD preview builds again with the rewind in the game.

## v1.02 (5 December 2026)

- **Home screen**: a slideshow of neon car sketches and a new title font
- **HUD**: move and resize every piece with the mouse, in the launcher or in a race (F6); the preview is built into the launcher
- **Opponents**: ranked best to worst; rename drivers, change their country, pick rivals; **Create opponents.txt**
- **Controls**: controller pictures with lit buttons
- **Easier install**: keys from RPCS3, firmware and game updates from Sony's own servers, each on your press
- **Track Editor (early)**: draw your own tracks and race them, in the launcher, a phone's browser or the Android app
- **Fixes**: smoother frame pacing, and a crash guard for index buffers at unmapped addresses

## v1.01 (4 December 2026)

- **Build GT6.exe** in the launcher, from your own files, in about 2 minutes
- Races run at 60 fps from the first build: the SPU code is built from your own game files
- Night races: lights no longer show through walls
- No game code in the source: the native SPU kernels read the code they expect from your game when it starts

## v1.00 (3 December 2026)

- First release: the recompiler, the runtime and GT6 Launcher
