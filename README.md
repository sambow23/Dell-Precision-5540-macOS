# Dell Precision 5540
<img src="https://github.com/user-attachments/assets/15f5df39-a308-485f-a966-46b70937a8d3" width="650" />

| Hardware  | |
| ------------- | ------------- |
| CPU  | Intel® Core™ i7-9850H |
| RAM  | 32GB DDR4 |
| GPU  | Intel UHD Graphics 630  |
| dGPU  | NVIDIA Quadro T1000 Mobile 4GB  |
| Network  | Intel Wireless-AC 9260  |
| Storage  | Samsung SSD 980 PRO 2TB |
| OS  | NixOS, macOS Sequoia 15.7.5 |
| Screen  | 15.6" 3840x2160 Touchscreen  | 

> [!CAUTION]
> [You must set the EFI Variables before booting this EFI](https://github.com/sambow23/Dell-Precision-5540-macOS/discussions/6)

## Issues
#### [Headphones](https://github.com/sambow23/Dell-Precision-5540-macOS/issues/4)

## Hardware compatibility

#### What works
- CPU power management
- GPU acceleration and video codecs
- SSD
- Wi-Fi
- Bluetooth
- All USB ports
- USB-C Video
- Trackpad
- Touchscreen 
- FN Keys
- Webcam
- Screen Brightness
- Battery percentage
- Sleep
- HDMI Out
- [Thunderbolt](./tools/README.md)
- Internal Audio (Speakers, Headphones, Microphone)
- [Fingerprint Reader](./tools/README.md)

#### Untested
- iCloud Services

#### Not working
- dGPU (Can work with Null-moth drivers, but this laptop lacks MUX or any video output for this card, so it's preferrable to just leave it off)
