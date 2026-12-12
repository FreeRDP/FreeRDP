{
  description = "FreeRDP for Apple Silicon Macs";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";
  };

  outputs =
    { self, nixpkgs }:
    let
      system = "aarch64-darwin";
      pkgs = nixpkgs.legacyPackages.${system};
      freerdp = pkgs.callPackage ./packaging/nix/package.nix { src = self; };
    in
    {
      packages.${system} = {
        default = freerdp;
        ffmpeg = freerdp.override { withFfmpeg = true; };
      };
    };
}
