{
  description = "Wayland VA-API DMA-BUF EGL video wallpaper";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems
        (system: f nixpkgs.legacyPackages.${system});
    in {
      packages = forAllSystems (pkgs: let
        wallpaper = pkgs.stdenv.mkDerivation {
          pname = "wallpaper";
          version = "0.1.0";
          src = self;

          nativeBuildInputs = with pkgs; [
            meson
            ninja
            pkg-config
            wayland-scanner
          ];

          buildInputs = with pkgs; [
            wayland
            wayland-protocols
            ffmpeg
            libdrm
            libGL
          ];

          meta = with pkgs.lib; {
            description = "Wayland VA-API DMA-BUF EGL video wallpaper";
            license = licenses.mit;
            platforms = platforms.linux;
            mainProgram = "wallpaper";
          };
        };
      in {
        default = wallpaper;
        wallpaper = wallpaper;
      });

      apps = forAllSystems (pkgs: {
        default = {
          type = "app";
          program = "${self.packages.${pkgs.system}.default}/bin/wallpaper";
        };
      });

      devShells = forAllSystems (pkgs: {
        default = pkgs.mkShell {
          packages = with pkgs; [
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
        };
      });
    };
}
