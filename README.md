# ExpertRemote

## What is it?

ExpertRemote is a Linux application for remote controlling Expert 2k-FA power amplifiers (including models 1.3k and 1.5k) through a web based interface, which is provided by the application's built-in web server.

## Screenshot

<img width="1334" height="547" alt="image" src="https://github.com/user-attachments/assets/921d98bd-0724-4cc1-9143-5a54ea11e60e" />

## Limitations

Some functionality has yet to be implemented, due to a lack of protocol documentation. This concerns:
 - On
 - Off (intentionally disabled since you can't power it back on again from remote)
 - L and C tuning
 - CAT selection

## Supported

Currently supported:
 - Cycle power (min/mid/max)
 - Setup (SET) menus for antennas etc
 - Tune button seems to do the job
 - Temperature monitor
 - Band selection, + and -
 - Switch between operate and standby mode
 - Input port selection
 - Live monitoring of forwarded (output) power, V/A, etc.

## Build

Download the repo, run "make" from command line. The executable can be run as-is, using the files for the web interface found in the web directory.

Running "make test" will show how I run the app, make adjustments to suit your environment (in terms of USB and TCP port)

## AI assistance

AI assistance was used, specifically on the GUI frontend part. I'm not a front-end guy, would you rather it looked like shit?

## Author

73 de LB5SH Stian
