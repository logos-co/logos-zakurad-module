{
  description = "Logos zakurad_module: a Zcash node (Zakura), in-process with embedded CompactTxStreamer gRPC and JSON-RPC over IPC.";

  inputs = {
    logos-module-builder.url = "github:logos-co/logos-module-builder";
    logos-zakura-nix = {
      url = "github:logos-co/logos-zakura-nix";
      inputs.logos-nix.follows = "logos-module-builder/logos-nix";
      inputs.nixpkgs.follows = "logos-module-builder/nixpkgs";
    };
  };

  outputs = inputs@{ logos-module-builder, logos-zakura-nix, ... }:
    let
      lib = logos-module-builder.inputs.nixpkgs.lib;
      systems = [ "aarch64-darwin" "x86_64-darwin" "aarch64-linux" "x86_64-linux" "x86_64-windows" ];
      module = logos-module-builder.lib.mkLogosModule {
        src = ./.;
        configFile = ./metadata.json;
        flakeInputs = inputs;
        externalLibInputs.zakurad_c = {
          input = logos-zakura-nix;
          packages.default = "libzakurad_c";
        };
      };
    in
    {
      packages = lib.genAttrs systems (system: module.packages.${system});
    };
}
