# STAP (**s**hitty **t**erminal **a**udio **p**layer)
Terminal audio player supporting mp3, wav and flac. Made in C with miniaudio.

# Install
Compile steps:
  1. Install ``libminiaudio-dev`` using your package manager
  2. Run the make file

Install:
  1. Compile the code (``make``)
  2. ``sudo mv stap /bin/`` (or ``/usr/bin/``)

# Usage
``stap <file>``
file:
    - dir (``stap ~/Music/MyPlaylist/``)
    - file (``stap '~/Music/MyPlaylist/Weezer - Holiday.mp3'``)

Parameters (in application):
h - prints help
v - prints metadata
q - quits
n - skips song
p - pauses song

If you selected a file then it will play it on repeat
If you selected a directory then it will put all files from that dir into a array and play that array on repeat (doesn't skip non-music files, TL;DR; this is a *shitty* audio player lol.)
