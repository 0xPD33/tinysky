{
  description = "bg-thingy, a wallpaper that follows the sun and draws one frame per tick";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
    in {
      packages.${system}.default = pkgs.stdenv.mkDerivation {
        pname = "bg-thingy";
        version = "0.1.0";
        src = ./.;
        nativeBuildInputs = [ pkgs.pkg-config pkgs.wayland-scanner ];
        buildInputs = [ pkgs.wayland pkgs.wayland-protocols pkgs.wlr-protocols ];
        makeFlags = [ "PREFIX=$(out)" ];
        meta.mainProgram = "bg-thingy";
      };

      devShells.${system}.default = pkgs.mkShell {
        inputsFrom = [ self.packages.${system}.default ];
      };
    };
}
