MicForge for Windows (early test build)
=======================================

MicForge cleans up your microphone (noise removal, voice gate, compressor and more) and keeps other people
in the room off your mic.

1. Install a virtual audio cable, once
   Windows apps can only use a microphone that has a driver, so MicForge plays your processed voice into a
   virtual audio cable. VB-CABLE is free: https://vb-audio.com/Cable/  Run its installer as administrator,
   then restart Windows. (MicForge doesn't include or install any driver itself.)
   Installing any audio driver briefly resets all your sound devices; that's normal, and so is the restart.
   AFTER RESTARTING, check Settings > System > Sound: VB-CABLE often makes itself the default OUTPUT
   ("CABLE Input") and default INPUT ("CABLE Output"). Set your speakers/headphones back as the default
   output, otherwise call audio goes into the cable and the other people hear themselves (echo, feedback).
   MicForge warns you at the top of its window if this is the case.

2. Run MicForge
   Unzip this folder anywhere you like (for example Documents\MicForge) and run micforge.exe. If Windows
   SmartScreen warns about an unknown publisher, choose "More info" > "Run anyway" (this build isn't signed
   yet). If MicForge can't hear your microphone, allow it in Settings > Privacy & security > Microphone >
   "Let desktop apps access your microphone".

3. Pick your microphone in MicForge, then choose the cable in your apps
   - In MicForge: Audio Devices > your microphone. "Send my processed voice to" should show the cable
     ("CABLE Input"); it's picked automatically.
   - In Discord, OBS, Teams or your browser: choose "CABLE Output (VB-Audio Virtual Cable)" as the
     microphone, and turn off the app's own noise suppression, echo cancellation and automatic gain.
   - Don't make "CABLE Output" your Windows default microphone if MicForge uses the default: MicForge never
     listens to the cable it plays into, but other apps may get confused.

Not in this build yet: system-wide keyboard shortcuts, running plugins in a separate process (plugins run
inside MicForge), plugin windows, LV2 plugins, an installer. Settings: %APPDATA%\MicForge\MicForge.ini.
Logs and Setup recordings: under %LOCALAPPDATA%\MicForge.

Report problems at https://github.com/StuartW-Source/micforge/issues (Diagnostics > "Save report" makes a
report without personal details).
