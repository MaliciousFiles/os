To run smth with graphics enabled:

Download either TightVNC(Windows) or TigerVNC(Apple). 

In VS code, while SSHed in, go to the ports tab next to the terminal tab in the bottom middle of the screen, and add a new port (Just do 5993). The forwarded address should say localhost::5993. 

shellscript to run graphics_test:

make -s graphics_test.test QEMU_DEBUG="-display vnc=127.0.0.1:93"

Then on your local machine, open up TightVNC viewer, and for the Remote Host, enter in:

127.0.0.1::5993

You should be able to see the window now. The program never ends, so just x out of the window on your local machine when you want it to stop, and ctrl+c in the terminal to terminate the program.