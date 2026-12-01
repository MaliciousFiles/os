`Window_Framebuffer.c` is the port for our classicube window setup. You can look at the Window_* files in minecraft/classicube/src/ for reference, that is where I got these from. If the IO teams just fill this out, I am pretty sure? fairly? somewhat? certain that I can do the rest of the port. 

Audio team can also look at the window_framebuffer to figure out what to do, but audio isnt require for MVP.

If running Classicube, go to stdlib.h and set the macro(obvious which one) to 1, this is gimmicky setup for now, should be fixed when the virtual mem team does their thing so this should never be needed? RN with the baseline theres 1, not enough mem, 2 we need free and stuff to work so it doesnt just overflow after a few frames, and realloc impled. 

Texture files aren't automatically built into the executable, (minecraft/classicube/misc/cc_textures.zip). For a MVP dem, we can put it on the image at that path, or embed it ourselves.

Also we need better timer stuff, should be complete with the inputs from the syscalls team.

dynamic loading + most java esque syscalls not needed for this minimal build.
Audio and networking are also pretty optional.



