# Purpose

The purpose of this project is to use the 10" ESP32 display to

## ESP Device

1. Connect to the blink Sync Module 2 by emulating a USB Thumb drive
  1.a As camera files are stored to the emulated USB thumb drive from the Sync Module, save to a configured attached drive - configurable SMB / share / user / password
  1.b capture a still for each camera for displaying

2. Display screens
  2.a A summary screen with up to 4 cameras on the display (refresh rate configurable)
  2.b Tapping on one of the camera images will show a live view, with sound and microphone - mute mic, speaker volumne / off, refresh rate
  2.c An options screen to configure everything needed - JSON config is stored in the NAS and has trees for System wide settings (eg alerts etc), ESP device, Webapp

3. Change detection / alerts
  3.a configure areas on a camera to detect changes
  3.b Alert to a email or slack/discord etc (use an open source library that connects to a lot of chat/alert systems)


## Webapp

1. A webapp running on the home server that can access the stored files
  1.a access via login integration to pangolin
  1.b Same functionality as the ESP device to view and listen and talk 


## Firmware

1. Research if there is an open source replacement firmware for th eblink cameras, Sync Module 2, Doorbell


I can connect the camewras up to the USB if required to intterrogate them.

Initial approach is to do massive research on th eapoproach, functionality, pull down sample popen source projects other peopler have done (maybe this exists somewhere and we don't need ot code it, or only need o code some)


------

