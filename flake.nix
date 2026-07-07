{
  description = "wtype fork with a keycode-allowlist fix for reliable text input into browsers and Electron apps";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";

  outputs =
    { self, nixpkgs }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in
    {
      # Patched wtype built straight from this repo's sources. Reuses nixpkgs'
      # meson recipe (deps/build steps) and only swaps in our source tree, so
      # it tracks whatever branch/commit the flake is pinned to.
      packages = forAllSystems (pkgs: rec {
        wtype = pkgs.wtype.overrideAttrs (old: {
          pname = "wtype";
          version = "0.4-stt-fix";
          src = self;
          # Upstream nixpkgs carries no patches for wtype; our tree already
          # includes the fix, so keep the patch list empty explicitly.
          patches = [ ];
        });
        default = wtype;
      });
    };
}
