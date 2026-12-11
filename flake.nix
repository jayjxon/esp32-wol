{
  description = "Wake-on-LAN broker: ESP32-C3 MicroLink firmware, ESP8266 D1 polling firmware, president caller";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    { self, nixpkgs }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
    in
    {
      devShells = forAllSystems (
        system:
        let
          pkgs = import nixpkgs { inherit system; };
        in
        {
          default = pkgs.mkShell {
            # Build/flash deps for firmware-d1 (PlatformIO fetches the
            # espressif8266 platform/toolchain on first build) and for talking
            # to the board directly (chip id, flashing, serial).
            packages = with pkgs; [
              platformio
              esptool
            ];
            shellHook = ''
              echo "esp32-wol dev shell: pio + esptool available"
            '';
          };
        }
      );
    };
}
