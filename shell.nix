{ pkgs ? import <nixpkgs> {}}:

pkgs.mkShell{
  buildInputs = with pkgs; [
    gcc
    pkg-config
    meson
    ninja
    wayland
    wayland-scanner
    wayland-protocols
    ffmpeg
    libdrm
    libGL
  ];
}
