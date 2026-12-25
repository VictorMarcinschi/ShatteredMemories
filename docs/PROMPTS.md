# Button pictures

The game keeps the pictures of the Wii Remote's and Nunchuk's buttons in one texture. The renderer knows it by a hash
of its content and draws its own in place: keys and mouse, Xbox buttons or PlayStation buttons, with your bindings.
They are drawn at run time from shapes and a Windows font, at eight times the size, so they stay sharp at 4K.

The pictures follow the device used last. `SHSM_PROMPTS_DEVICE=keyboard, xbox, playstation` fixes one;
`SHSM_PROMPTS=0` shows the game's own. `runtime/gpu/prompts.cpp` holds the hash and the cells' places.

The hints for holding things ("A + B Grab") also get the picture of what moves the thing: the left stick, or the mouse.
`runtime/input/hint_texts.cpp` changes those texts in the game's table once a language is loaded.
