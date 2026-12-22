# rom/

Put **your own** disc image of *Dance Dance Revolution Ultramix 4* (USA, title ID
`4B4E0037`) here. Any name ending in `.iso` works, as long as it is the only one;
`rom/game.iso` is used first. Both plain XISO images and full disc images are read.

The build checks that the disc's `default.xbe` is the one this project was made
from (SHA-1 `72d9541ca3080691f5bfc8a6f0b5c2b8911f3742`), and stops if it is not.

Everything in this directory except this README is ignored by git. Never commit
or share game images. Then double-click `build-desktop.cmd` in the folder above
(Windows), or run `sh build-desktop.sh` (Linux).
