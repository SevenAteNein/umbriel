{
  config,
  pkgs,
  lib,
  ...
}:
let
  cfg = config.programs.umbriel;
  tomlFormat = pkgs.formats.toml { };

  generateToml =
    name: value:
    if lib.isString value then
      pkgs.writeText name value
    else if builtins.isPath value || lib.isStorePath value then
      value
    else
      tomlFormat.generate name value;

  # Noctalia's Umbriel template writes noctalia.toml beside config.toml and
  # its hook appends that file to [include.optional] files. The hook cannot
  # edit the read-only config.toml written here, so add the entry ourselves:
  # last, as the hook would, unless the user already lists it.
  withNoctaliaTheme =
    settings:
    let
      files = settings.include.optional.files or [ ];
      listed = builtins.any (file: baseNameOf file == "noctalia.toml") files;
    in
    if !cfg.includeNoctaliaTheme || !builtins.isAttrs settings || listed then
      settings
    else
      lib.recursiveUpdate settings { include.optional.files = files ++ [ "noctalia.toml" ]; };
in
{
  imports = [
    (lib.mkRemovedOptionModule [
      "programs"
      "umbriel"
      "validateConfig"
    ] "Build-time validation was removed. Umbriel reports configuration errors at runtime.")
  ];

  options.programs.umbriel = {
    enable = lib.mkEnableOption "Umbriel, a Wayland compositor built on wlroots";

    package = lib.mkOption {
      type = lib.types.nullOr lib.types.package;
      default = null;
      description = "The umbriel package to install.";
    };

    includeNoctaliaTheme = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Whether an attrset `settings` also includes `noctalia.toml`, the
        colors Noctalia's Umbriel theme template writes next to
        {file}`config.toml`. That template's hook normally adds this include
        to {file}`config.toml` itself, but cannot edit the read-only file
        this module writes, so without it Umbriel keeps its default colors
        whatever the Noctalia theme. The include is optional: a missing file
        is ignored. A raw TOML string or path is written as given; add the
        include there yourself.
      '';
    };

    settings = lib.mkOption {
      type =
        with lib.types;
        nullOr (oneOf [
          tomlFormat.type
          str
          path
        ]);
      default = null;
      description = ''
        Configuration written to {file}`$XDG_CONFIG_HOME/umbriel/config.toml`.
        Leave null to use the configuration packaged with Umbriel.

        Can be written as:
          - A Nix attrset (converted to TOML via nixpkgs' tomlFormat)
          - A raw TOML string
          - A path to a `.toml` file

        See {file}`examples/config.toml` in the Umbriel repository for every available option.
      '';
      example = lib.literalExpression ''
        {
          general.autostart = [ "noctalia" ];
          layout.gap = 5;
          input.keyboard.layout = "de";
          keybinds = {
            "Mod+Return" = "spawn kitty";
            "Mod+Q" = "window-close";
            "Mod+R" = "spawn noctalia msg panel-toggle launcher";
          };
        }
      '';
    };
  };

  config = lib.mkIf cfg.enable {
    home.packages = lib.optional (cfg.package != null) cfg.package;

    xdg.configFile = lib.mkIf (cfg.settings != null) {
      "umbriel/config.toml".source = generateToml "umbriel-config.toml" (withNoctaliaTheme cfg.settings);
    };
  };

  _class = "homeManager";
}
