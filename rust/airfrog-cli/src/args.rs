// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The command tree, `airfrog SUBJECT VERB`.  Each command's options follow
//! `onerom`'s CLI rules: every value follows an option, and every option has
//! help and a one-word value name.

use std::net::Ipv4Addr;
use std::path::PathBuf;

use clap::builder::TypedValueParser;
use clap::{Args, Subcommand};

use crate::schema::text;

/// The Airfrog commands.
#[derive(Debug, Subcommand)]
pub enum Command {
    /// List Airfrogs on the local network
    Scan(NoArgs),

    /// Install Airfrog firmware and set its settings over serial
    ///
    /// Erases the settings and extensions of an Airfrog that has them. Airfrog
    /// is left in AP mode without --wifi-ssid.
    Commission(CommissionArgs),

    /// Display Airfrog serial output
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Monitor(MonitorArgs),

    /// A Raspberry Pi Pico or Pico 2 used with Airfrog
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Pico(PicoArgs),

    /// Display the Airfrog hardware and firmware
    Inspect(SerialArgs),

    /// Install Airfrog firmware
    ///
    /// Installs the latest release for the model of this Airfrog by default.
    /// Airfrog restarts into the new firmware.
    Program(ProgramArgs),

    /// Restart Airfrog
    ///
    /// Airfrog restarts once no client or extension is using the target.
    Reboot(SerialArgs),

    /// The Airfrog status LED and RGB LEDs
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Led(LedArgs),

    /// The Airfrog connection to a WiFi network
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Wifi(WifiArgs),

    /// The Airfrog access point
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    ApMode(ApModeArgs),

    /// The Airfrog name on the network
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Hostname(HostnameArgs),

    /// The password that protects Airfrog
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Password(PasswordArgs),

    /// Other names for Airfrog, for example a DNS entry on a router
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    HostAlias(HostAliasArgs),

    /// Websites that connect to Airfrog without asking
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    AuthorisedWebsite(AuthorisedWebsiteArgs),

    /// Installed extensions
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Extension(ExtensionArgs),

    /// Extensions in the Airfrog Extension Repository that aren't installed
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    AvailableExtension(AvailableExtensionArgs),

    /// The target: the board Airfrog is connected to
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    Target(TargetArgs),

    /// The board type, boot window, target check interval and Airfrog recovery
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    TargetSettings(TargetSettingsArgs),

    /// The board types Airfrog supports
    #[command(
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    TargetBoard(TargetBoardArgs),
}

impl Command {
    /// Whether the command uses an Airfrog, which `--airfrog` selects.
    pub fn uses_airfrog(&self) -> bool {
        !matches!(
            self,
            Command::Scan(_) | Command::Commission(_) | Command::Monitor(_) | Command::Pico(_)
        )
    }

    /// `--serial-adapter` on a command that works over WiFi and over serial.
    pub fn serial_adapter(&self) -> Option<&str> {
        match self {
            Command::Inspect(args) | Command::Reboot(args) => args.serial_adapter.as_deref(),
            Command::Led(args) => args.serial.serial_adapter.as_deref(),
            Command::Wifi(args) => args.serial.serial_adapter.as_deref(),
            Command::ApMode(args) => args.serial.serial_adapter.as_deref(),
            Command::Hostname(args) => args.serial.serial_adapter.as_deref(),
            Command::Password(args) => args.serial.serial_adapter.as_deref(),
            Command::HostAlias(args) => args.serial.serial_adapter.as_deref(),
            Command::AuthorisedWebsite(args) => args.serial.serial_adapter.as_deref(),
            Command::Extension(args) => args.serial.serial_adapter.as_deref(),
            Command::AvailableExtension(args) => args.serial.serial_adapter.as_deref(),
            Command::Target(args) => match &args.command {
                TargetCommand::Inspect(args) => args.serial_adapter.as_deref(),
                TargetCommand::Reset(_)
                | TargetCommand::Peek(_)
                | TargetCommand::Poke(_)
                | TargetCommand::Program(_) => None,
            },
            Command::TargetSettings(args) => args.serial.serial_adapter.as_deref(),
            Command::TargetBoard(args) => args.serial.serial_adapter.as_deref(),
            Command::Scan(_)
            | Command::Commission(_)
            | Command::Monitor(_)
            | Command::Pico(_)
            | Command::Program(_) => None,
        }
    }
}

/// A command without options.
#[derive(Debug, Args)]
pub struct NoArgs {}

/// The option of the commands that work over WiFi and over serial.
#[derive(Debug, Args)]
pub struct SerialArgs {
    /// Port of the USB serial adapter connected to Airfrog. Used in place of
    /// WiFi, without logging in. Conflicts with --airfrog and
    /// --airfrog-password.
    #[arg(long, value_name = "PORT", global = true, display_order = 900)]
    pub serial_adapter: Option<String>,
}

#[derive(Debug, Args)]
pub struct CommissionArgs {
    /// The Airfrog model to commission.
    #[arg(long, value_name = "MODEL", ignore_case = true, value_parser = model_parser())]
    pub model: u16,

    /// Release to install, for example 0.3.0. The latest release by default.
    /// Conflicts with --firmware.
    #[arg(long, value_name = "VERSION", conflicts_with = "firmware", value_parser = parse_version)]
    pub version: Option<String>,

    /// Local Airfrog factory image, airfrog-MODEL.factory.bin. Conflicts with
    /// --version.
    #[arg(long, visible_alias = "fw", value_name = "FILE")]
    pub firmware: Option<PathBuf>,

    /// Port of the USB serial adapter connected to Airfrog. Without it, the
    /// only USB serial port is used.
    #[arg(long, value_name = "PORT")]
    pub serial_adapter: Option<String>,

    /// WiFi network name. Without it Airfrog is left in AP mode.
    #[arg(long, value_name = "NAME", value_parser = parse_network_name)]
    pub wifi_ssid: Option<String>,

    /// WiFi password. Empty for an open network. Without it the password is
    /// prompted for. Requires --wifi-ssid.
    #[arg(long, value_name = "PASSWORD", requires = "wifi_ssid", value_parser = parse_wifi_password)]
    pub wifi_password: Option<String>,

    #[arg(long, value_name = "BOOL", num_args = 0..=1,
        default_missing_value = "true", value_parser = clap::builder::BoolishValueParser::new(),
        hide_possible_values = true, help = "Uses less power. Airfrog responds more slowly. [true|false]")]
    pub wifi_power_save: Option<bool>,

    /// Hostname: 1 to 63 letters, digits and hyphens, not starting or ending
    /// with a hyphen.
    #[arg(long, value_name = "HOSTNAME", value_parser = parse_hostname)]
    pub hostname: Option<String>,

    /// Password to set on Airfrog.
    #[arg(long, value_name = "PASSWORD", value_parser = clap::builder::NonEmptyStringValueParser::new())]
    pub airfrog_password: Option<String>,

    /// Host alias: labels of letters, digits and hyphens separated by dots,
    /// for example airfrog.lan. Can be repeated.
    #[arg(long, value_name = "ALIAS", value_parser = parse_host_alias)]
    pub host_alias: Vec<String>,

    #[arg(long, value_name = "BOOL", num_args = 0..=1,
        default_missing_value = "true", value_parser = clap::builder::BoolishValueParser::new(),
        hide_possible_values = true,
        help = "Whether the target can reinstall Airfrog firmware and erase Airfrog settings when Airfrog boots. Off by default. [true|false]")]
    pub airfrog_recovery: Option<bool>,

    /// Website that connects to Airfrog without asking: a host name or IP
    /// address with optional http(s):// and :port. Can be repeated.
    #[arg(long, value_name = "WEBSITE", value_parser = parse_website)]
    pub authorised_website: Vec<String>,

    /// Verifies the flash after writing.
    #[arg(long)]
    pub verify: bool,

    /// Displays the Airfrog log after commissioning, from boot, until Ctrl-C.
    /// Conflicts with --batch.
    #[arg(long, conflicts_with = "batch")]
    pub follow: bool,

    /// Commissions one Airfrog after another with the same settings. Conflicts
    /// with --follow.
    #[arg(long, visible_aliases = ["multiple", "multi"])]
    pub batch: bool,
}

#[derive(Debug, Args)]
pub struct MonitorArgs {
    #[command(subcommand)]
    pub command: MonitorCommand,
}

#[derive(Debug, Subcommand)]
pub enum MonitorCommand {
    /// Display the Airfrog log until Ctrl-C
    Log(MonitorLogArgs),
}

#[derive(Debug, Args)]
pub struct MonitorLogArgs {
    /// Port of the USB serial adapter connected to Airfrog. Without it, the
    /// only USB serial port is used.
    #[arg(long, value_name = "PORT")]
    pub serial_adapter: Option<String>,

    /// File the log is also written to, replacing its contents.
    #[arg(long, short, visible_alias = "out", value_name = "FILE")]
    pub output: Option<PathBuf>,
}

#[derive(Debug, Args)]
pub struct PicoArgs {
    #[command(subcommand)]
    pub command: PicoCommand,
}

#[derive(Debug, Subcommand)]
pub enum PicoCommand {
    /// Program a Pico in BOOTSEL mode
    #[command(
        subcommand_value_name = "FIRMWARE",
        subcommand_help_heading = "Firmware"
    )]
    Program(PicoProgramArgs),
}

#[derive(Debug, Args)]
pub struct PicoProgramArgs {
    #[command(subcommand)]
    pub command: PicoProgramCommand,
}

#[derive(Debug, Subcommand)]
pub enum PicoProgramCommand {
    /// Serial adapter firmware, for commissioning Airfrog
    ///
    /// Programs the only Pico in BOOTSEL mode with the latest release by
    /// default.
    SerialAdapter(PicoSerialAdapterArgs),
}

#[derive(Debug, Args)]
pub struct PicoSerialAdapterArgs {
    /// Local serial adapter firmware, a UF2 file.
    #[arg(long, visible_alias = "fw", value_name = "FILE")]
    pub firmware: Option<PathBuf>,
}

#[derive(Debug, Args)]
pub struct ProgramArgs {
    /// Release to install, for example 0.3.0. The latest release by default.
    /// Conflicts with --firmware.
    #[arg(long, value_name = "VERSION", conflicts_with = "firmware", value_parser = parse_version)]
    pub version: Option<String>,

    /// Local Airfrog firmware image. Unsigned firmware, or firmware older than
    /// Airfrog's, installs only over the AP started with the recovery button.
    /// Conflicts with --version.
    #[arg(long, visible_alias = "fw", value_name = "FILE")]
    pub firmware: Option<PathBuf>,
}

#[derive(Debug, Args)]
pub struct LedArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: LedCommand,
}

#[derive(Debug, Subcommand)]
pub enum LedCommand {
    /// Display the status LED settings and the RGB LED colours
    Inspect(NoArgs),

    /// Change the status LED setting
    Update(LedUpdateArgs),

    /// Override the status LED
    ///
    /// An override lasts until it's cleared or Airfrog restarts.
    #[command(subcommand_value_name = "MODE", subcommand_help_heading = "Modes")]
    Status(LedStatusArgs),

    /// Set the RGB LED colours
    Rgb(LedRgbArgs),

    /// Flash the status LED to identify Airfrog
    Locate(NoArgs),
}

#[derive(Debug, Args)]
#[command(group = clap::ArgGroup::new("led_update").required(true).multiple(true))]
pub struct LedUpdateArgs {
    #[arg(long, value_name = "BOOL", group = "led_update", num_args = 0..=1,
        default_missing_value = "true", value_parser = clap::builder::BoolishValueParser::new(),
        hide_possible_values = true, help = "Whether the status LED is disabled. When disabled it is off unless overridden. [true|false]")]
    pub status_led_disabled: Option<bool>,
}

#[derive(Debug, Args)]
pub struct LedStatusArgs {
    #[command(subcommand)]
    pub command: LedStatusCommand,
}

#[derive(Debug, Subcommand)]
pub enum LedStatusCommand {
    /// Clear the override
    Auto(NoArgs),

    /// Turn the status LED off
    Off(NoArgs),

    /// Turn the status LED on
    On(NoArgs),
}

#[derive(Debug, Args)]
pub struct LedRgbArgs {
    /// Colour of an LED either as a colour or as #RRGGBB. Use once per LED, starting
    /// with the on-board LED. The supported colours are red, green, blue, white, yellow,
    /// cyan, magenta, orange, purple and pink. Use colour off to turn an LED off.
    #[arg(long, value_name = "COLOUR", required = true, value_parser = parse_colour)]
    pub colour: Vec<[u8; 3]>,

    /// Sets the current colours. The default without --boot.
    #[arg(long)]
    pub current: bool,

    /// Sets the boot colours.
    #[arg(long)]
    pub boot: bool,
}

#[derive(Debug, Args)]
pub struct WifiArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: WifiCommand,
}

#[derive(Debug, Subcommand)]
pub enum WifiCommand {
    /// Display the WiFi connection and settings
    Inspect(NoArgs),

    /// Change WiFi power save and the rescan settings
    Update(WifiUpdateArgs),

    /// List the WiFi networks Airfrog can see
    Scan(NoArgs),

    /// Join a WiFi network
    ///
    /// Airfrog leaves the network it has joined. Every connection to Airfrog
    /// closes.
    Join(WifiJoinArgs),
}

#[derive(Debug, Args)]
#[command(group = clap::ArgGroup::new("wifi_update").required(true).multiple(true))]
pub struct WifiUpdateArgs {
    #[arg(long, value_name = "BOOL", group = "wifi_update", num_args = 0..=1,
        default_missing_value = "true", value_parser = clap::builder::BoolishValueParser::new(),
        hide_possible_values = true, help = "Uses less power. Airfrog responds more slowly. [true|false]")]
    pub wifi_power_save: Option<bool>,

    /// How often Airfrog looks for a stronger access point of the network it
    /// has joined. 0 to disable, otherwise at least 60.
    #[arg(long, value_name = "SECONDS", group = "wifi_update", value_parser = parse_rescan_interval)]
    pub rescan_interval: Option<u32>,

    /// How much stronger another access point of the network must be for
    /// Airfrog to join it. 1 to 100.
    #[arg(long, value_name = "DB", group = "wifi_update", value_parser = parse_rescan_threshold)]
    pub rescan_threshold: Option<u16>,
}

#[derive(Debug, Args)]
pub struct WifiJoinArgs {
    /// Network name.
    #[arg(long, value_name = "NAME", value_parser = parse_network_name)]
    pub wifi_ssid: String,

    /// WiFi password. Empty for an open network. Without it or
    /// --retain-wifi-password the password is prompted for. Conflicts with
    /// --retain-wifi-password.
    #[arg(long, value_name = "PASSWORD", value_parser = parse_wifi_password)]
    pub wifi_password: Option<String>,

    /// Retains the stored WiFi password. Conflicts with --wifi-password.
    #[arg(long, conflicts_with = "wifi_password")]
    pub retain_wifi_password: bool,

    /// Static IP address. DHCP without it. Requires --subnet-mask.
    #[arg(long, value_name = "ADDRESS", requires = "subnet_mask", value_parser = parse_ip_address)]
    pub ip_address: Option<Ipv4Addr>,

    /// Static IP subnet mask. Requires --ip-address.
    #[arg(long, value_name = "MASK", requires = "ip_address", value_parser = parse_subnet_mask)]
    pub subnet_mask: Option<Ipv4Addr>,

    /// Router address. Requires --ip-address.
    #[arg(long, value_name = "ADDRESS", requires = "ip_address", value_parser = parse_address)]
    pub gateway: Option<Ipv4Addr>,

    /// DNS server address. Requires --ip-address.
    #[arg(long, value_name = "ADDRESS", requires = "ip_address", value_parser = parse_address)]
    pub dns_server: Option<Ipv4Addr>,
}

#[derive(Debug, Args)]
pub struct ApModeArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: ApModeCommand,
}

#[derive(Debug, Subcommand)]
pub enum ApModeCommand {
    /// Display AP mode
    Inspect(NoArgs),

    /// Stop AP mode
    ///
    /// After Airfrog joins a WiFi network, AP mode remains active for 2
    /// minutes while a device is connected to it.
    Off(NoArgs),

    /// Change the AP's network name and password
    ///
    /// Works only over the AP. Every connection over the AP closes.
    Update(ApModeUpdateArgs),
}

#[derive(Debug, Args)]
pub struct ApModeUpdateArgs {
    /// Network name.
    #[arg(long, value_name = "NAME", value_parser = parse_network_name)]
    pub ssid: String,

    /// Password. Without it the password is prompted for twice.
    #[arg(long, value_name = "PASSWORD")]
    pub password: Option<String>,
}

#[derive(Debug, Args)]
pub struct HostnameArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: HostnameCommand,
}

#[derive(Debug, Subcommand)]
pub enum HostnameCommand {
    /// Change the Airfrog hostname
    ///
    /// Airfrog reconnects to WiFi with the new name. Every connection to
    /// Airfrog closes.
    Update(HostnameUpdateArgs),
}

#[derive(Debug, Args)]
pub struct HostnameUpdateArgs {
    /// New hostname: 1 to 63 letters, digits and hyphens, not starting or
    /// ending with a hyphen.
    #[arg(long, value_name = "HOSTNAME", value_parser = parse_hostname)]
    pub hostname: String,
}

#[derive(Debug, Args)]
pub struct PasswordArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: PasswordCommand,
}

#[derive(Debug, Subcommand)]
pub enum PasswordCommand {
    /// Set a password on an Airfrog without one
    ///
    /// Every connection to Airfrog closes.
    Set(PasswordSetArgs),

    /// Change the Airfrog password
    ///
    /// Every connection to Airfrog closes.
    Update(PasswordSetArgs),

    /// Remove the Airfrog password
    ///
    /// Every connection to Airfrog closes.
    Remove(NoArgs),

    /// Replace a forgotten password without logging in
    ///
    /// Works only over the AP started by holding the recovery button for 3
    /// seconds. Every connection to Airfrog closes.
    Reset(PasswordSetArgs),
}

#[derive(Debug, Args)]
pub struct PasswordSetArgs {
    /// New password. Without it the password is prompted for twice.
    #[arg(long, value_name = "PASSWORD", value_parser = clap::builder::NonEmptyStringValueParser::new())]
    pub new_password: Option<String>,
}

#[derive(Debug, Args)]
pub struct HostAliasArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: HostAliasCommand,
}

#[derive(Debug, Subcommand)]
pub enum HostAliasCommand {
    /// List the host aliases
    List(NoArgs),

    /// Add a host alias
    Add(HostAliasItemArgs),

    /// Remove a host alias
    Remove(HostAliasItemArgs),
}

#[derive(Debug, Args)]
pub struct HostAliasItemArgs {
    /// Host alias: labels of letters, digits and hyphens separated by dots,
    /// for example airfrog.lan.
    #[arg(long, value_name = "ALIAS", value_parser = parse_host_alias)]
    pub host_alias: String,
}

#[derive(Debug, Args)]
pub struct AuthorisedWebsiteArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: AuthorisedWebsiteCommand,
}

#[derive(Debug, Subcommand)]
pub enum AuthorisedWebsiteCommand {
    /// List the authorised websites
    List(NoArgs),

    /// Add an authorised website
    Add(WebsiteArgs),

    /// Remove an authorised website
    Remove(WebsiteArgs),
}

#[derive(Debug, Args)]
pub struct WebsiteArgs {
    /// Website: a host name or IP address with optional http(s):// and
    /// :port, for example onerom.org.
    #[arg(long, value_name = "WEBSITE")]
    pub website: String,
}

#[derive(Debug, Args)]
pub struct ExtensionArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: ExtensionCommand,
}

#[derive(Debug, Subcommand)]
pub enum ExtensionCommand {
    /// List the installed extensions
    List(NoArgs),

    /// Install an extension
    Install(ExtensionInstallArgs),

    /// Update an extension, or every extension with a newer version
    ///
    /// Also reinstalls an extension built for another WAMR version.
    Update(ExtensionUpdateArgs),

    /// Remove an extension
    Remove(ExtensionNameArgs),
}

#[derive(Debug, Args)]
#[command(group = clap::ArgGroup::new("source").required(true))]
pub struct ExtensionInstallArgs {
    /// Extension in the Airfrog Extension Repository. Conflicts with --file.
    #[arg(long, value_name = "NAME", group = "source")]
    pub extension: Option<String>,

    /// Extension package file, NAME-VERSION.afx, or extension image file. A
    /// package or an unsigned image installs only over serial or the AP
    /// started with the recovery button. Conflicts with --extension.
    #[arg(long, value_name = "FILE", group = "source")]
    pub file: Option<PathBuf>,
}

#[derive(Debug, Args)]
#[command(group = clap::ArgGroup::new("which").required(true))]
pub struct ExtensionUpdateArgs {
    /// Extension to update. Conflicts with --all.
    #[arg(long, value_name = "NAME", group = "which")]
    pub extension: Option<String>,

    /// Updates every extension with a newer version. Conflicts with
    /// --extension.
    #[arg(long, short, group = "which")]
    pub all: bool,
}

#[derive(Debug, Args)]
pub struct ExtensionNameArgs {
    /// Extension to remove.
    #[arg(long, value_name = "NAME")]
    pub extension: String,
}

#[derive(Debug, Args)]
pub struct AvailableExtensionArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: AvailableExtensionCommand,
}

#[derive(Debug, Subcommand)]
pub enum AvailableExtensionCommand {
    /// List the extensions that aren't installed
    ///
    /// Lists the extensions for any target and for the target firmware
    /// Airfrog found.
    List(AvailableExtensionListArgs),
}

#[derive(Debug, Args)]
pub struct AvailableExtensionListArgs {
    /// Lists only the extensions whose name, description or author contains
    /// TEXT, ignoring case.
    #[arg(long, value_name = "TEXT")]
    pub filter: Option<String>,

    /// Also lists the extensions for other target firmware.
    #[arg(long)]
    pub all: bool,
}

#[derive(Debug, Args)]
pub struct TargetArgs {
    #[command(subcommand)]
    pub command: TargetCommand,
}

#[derive(Debug, Subcommand)]
pub enum TargetCommand {
    /// Display the target's MCU, firmware and board
    Inspect(SerialArgs),

    /// Reset the target
    ///
    /// Uses the reset pin, and the boot pin with --bootloader, of the board
    /// type in the target settings.
    Reset(TargetResetArgs),

    /// Read target memory over SWD
    ///
    /// Displays the data, or saves it with --output.
    Peek(TargetPeekArgs),

    /// Write target memory over SWD
    Poke(TargetPokeArgs),

    /// Program a UF2 file to target flash through the target bootloader
    ///
    /// The target reboots into the new firmware unless --bootloader or
    /// --no-reboot is used.
    Program(TargetProgramArgs),
}

#[derive(Debug, Args)]
pub struct TargetResetArgs {
    /// Resets the target into its bootloader.
    #[arg(long)]
    pub bootloader: bool,
}

#[derive(Debug, Args)]
pub struct TargetPeekArgs {
    /// Start address. Accepts decimal and hexadecimal (0x prefix).
    #[arg(long, short, visible_alias = "addr", value_name = "ADDRESS", value_parser = parse_u32)]
    pub address: u32,

    /// Bytes to read. Accepts decimal and hexadecimal (0x prefix).
    #[arg(long, short, visible_aliases = ["len", "size"], value_name = "LENGTH", value_parser = parse_length)]
    pub length: u32,

    /// File to save the data to.
    #[arg(long, short, visible_alias = "out", value_name = "FILE")]
    pub output: Option<PathBuf>,

    /// Bytes per access: 1, 2 or 4. The default is the widest the address and length allow.
    #[arg(long, value_name = "BYTES",
        value_parser = clap::builder::PossibleValuesParser::new(["1", "2", "4"])
            .map(|s| s.parse::<u32>().expect("a possible value")))]
    pub width: Option<u32>,
}

#[derive(Debug, Args)]
#[command(group = clap::ArgGroup::new("poke_data").required(true))]
pub struct TargetPokeArgs {
    /// Start address. Accepts decimal and hexadecimal (0x prefix).
    #[arg(long, short, visible_alias = "addr", value_name = "ADDRESS", value_parser = parse_u32)]
    pub address: u32,

    /// The bytes to write as hex digits, for example deadbeef.
    #[arg(long, value_name = "HEX", group = "poke_data", value_parser = parse_hex)]
    pub data: Option<Hex>,

    /// File whose contents are written.
    #[arg(long, value_name = "FILE", group = "poke_data")]
    pub file: Option<PathBuf>,

    /// Bytes per access: 1, 2 or 4. The default is the widest the address and length allow.
    #[arg(long, value_name = "BYTES",
        value_parser = clap::builder::PossibleValuesParser::new(["1", "2", "4"])
            .map(|s| s.parse::<u32>().expect("a possible value")))]
    pub width: Option<u32>,
}

#[derive(Debug, Args)]
pub struct TargetProgramArgs {
    /// UF2 file to program.
    #[arg(long, visible_alias = "fw", value_name = "FILE")]
    pub firmware: PathBuf,

    /// Reboots the target into its bootloader after programming. Conflicts
    /// with --no-reboot.
    #[arg(long)]
    pub bootloader: bool,

    /// Doesn't reboot the target after programming. It remains in its
    /// bootloader until it is reset. Conflicts with --bootloader.
    #[arg(long, short, conflicts_with = "bootloader")]
    pub no_reboot: bool,

    /// Reads the flash back and compares it with the UF2 file before any
    /// reboot.
    #[arg(long)]
    pub verify: bool,
}

#[derive(Debug, Args)]
pub struct TargetSettingsArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: TargetSettingsCommand,
}

#[derive(Debug, Subcommand)]
pub enum TargetSettingsCommand {
    /// Display the target settings
    Inspect(NoArgs),

    /// Change the target settings
    Update(TargetSettingsUpdateArgs),
}

#[derive(Debug, Args)]
#[command(group = clap::ArgGroup::new("target_update").required(true).multiple(true))]
pub struct TargetSettingsUpdateArgs {
    /// The target board type, which selects the Airfrog pin mapping, or
    /// automatic. Use 'target-board list' to list board types.
    #[arg(long, value_name = "BOARD", group = "target_update")]
    pub board_type: Option<String>,

    /// Delay after a target reset before Airfrog identifies the target. 0 to
    /// 10000, or automatic for the longest of any supported target firmware.
    #[arg(long, value_name = "MS", group = "target_update", value_parser = parse_boot_window)]
    pub boot_window: Option<u16>,

    /// How often Airfrog checks for a target reset or a new target. 0 to
    /// 65535. 0 disables the check.
    #[arg(long, value_name = "MS", group = "target_update", value_parser = parse_check_interval)]
    pub check_interval: Option<u16>,

    #[arg(long, value_name = "BOOL", group = "target_update", num_args = 0..=1,
        default_missing_value = "true", value_parser = clap::builder::BoolishValueParser::new(),
        hide_possible_values = true,
        help = "Whether the target can reinstall Airfrog firmware and erase Airfrog settings when Airfrog boots. Turning it on works only over serial, the AP during first setup or the AP started with the recovery button. [true|false]")]
    pub airfrog_recovery: Option<bool>,
}

#[derive(Debug, Args)]
pub struct TargetBoardArgs {
    #[command(flatten)]
    pub serial: SerialArgs,

    #[command(subcommand)]
    pub command: TargetBoardCommand,
}

#[derive(Debug, Subcommand)]
pub enum TargetBoardCommand {
    /// List the board types Airfrog supports, by target
    List(NoArgs),
}

/// A released model's key, for example `mini`, as its number.
pub(crate) fn model_parser() -> impl TypedValueParser<Value = u16> {
    use crate::schema::MODELS;
    clap::builder::PossibleValuesParser::new(MODELS.iter().map(|v| v.0)).map(|key| {
        MODELS
            .iter()
            .find(|v| v.0.eq_ignore_ascii_case(&key))
            .map(|v| v.1)
            .expect("a possible value")
    })
}

/// The colours a word stands for, with One ROM's `--colour` values.
const COLOURS: &[(&str, [u8; 3])] = &[
    ("red", [0xFF, 0x00, 0x00]),
    ("green", [0x00, 0xFF, 0x00]),
    ("blue", [0x00, 0x00, 0xFF]),
    ("white", [0xFF, 0xFF, 0xFF]),
    ("yellow", [0xFF, 0xFF, 0x00]),
    ("cyan", [0x00, 0xFF, 0xFF]),
    ("magenta", [0xFF, 0x00, 0xFF]),
    ("orange", [0xFF, 0x60, 0x00]),
    ("purple", [0x80, 0x00, 0xFF]),
    ("pink", [0xFF, 0x40, 0x60]),
    ("off", [0x00, 0x00, 0x00]),
];

/// A colour as red, green and blue: a word in [`COLOURS`], or hex as
/// #RRGGBB, 0xRRGGBB or RRGGBB, ignoring case.
pub(crate) fn parse_colour(s: &str) -> Result<[u8; 3], String> {
    let lower = s.to_ascii_lowercase();
    if let Some((_, rgb)) = COLOURS.iter().find(|(name, _)| *name == lower) {
        return Ok(*rgb);
    }
    let hex = lower
        .strip_prefix('#')
        .or_else(|| lower.strip_prefix("0x"))
        .unwrap_or(&lower);
    if hex.len() == 6 && hex.bytes().all(|b| b.is_ascii_hexdigit()) {
        let v = u32::from_str_radix(hex, 16).expect("hex digits");
        let [_, r, g, b] = v.to_be_bytes();
        return Ok([r, g, b]);
    }
    Err(text::args::NOT_COLOUR.to_string())
}

/// A website as `authorised-website add` accepts it, as its origin.
fn parse_website(s: &str) -> Result<String, String> {
    crate::network::website(s).ok_or_else(|| text::args::NOT_WEBSITE.to_string())
}

/// A number in decimal, or in hexadecimal with 0x.
pub fn parse_u32(s: &str) -> Result<u32, String> {
    let parsed = match s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        Some(hex) => u32::from_str_radix(hex, 16),
        None => s.parse(),
    };
    parsed.map_err(|e| e.to_string())
}

/// Bytes, from hex digits.
#[derive(Debug, Clone)]
pub struct Hex(pub Vec<u8>);

/// Bytes written as hex digits, two for each byte.
fn parse_hex(s: &str) -> Result<Hex, String> {
    if s.is_empty() {
        return Err(text::target::NO_DATA.to_string());
    }
    if !s.len().is_multiple_of(2) || !s.is_ascii() {
        return Err(text::target::INVALID_HEX.to_string());
    }
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16))
        .collect::<Result<_, _>>()
        .map(Hex)
        .map_err(|_| text::target::INVALID_HEX.to_string())
}

fn parse_length(s: &str) -> Result<u32, String> {
    match parse_u32(s)? {
        0 => Err(text::args::not_in(0, 1, u32::MAX.into())),
        n => Ok(n),
    }
}

/// A number as clap's own integer parser reads it, in `min` to `max`, or 0
/// where `zero`.
fn number(s: &str, min: u64, max: u64, zero: bool) -> Result<u64, String> {
    let n: i64 = s
        .parse()
        .map_err(|e: std::num::ParseIntError| e.to_string())?;
    match u64::try_from(n) {
        Ok(v) if (min..=max).contains(&v) || (zero && v == 0) => Ok(v),
        _ if zero => Err(text::args::not_zero_or_in(n, min, max)),
        _ => Err(text::args::not_in(n, min, max)),
    }
}

/// Whether `s` is 1 to `LABEL_MAX` letters, digits and hyphens.
fn label(s: &str) -> bool {
    (1..=airfrog_client::LABEL_MAX).contains(&s.len())
        && s.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
}

/// Whether `s` is a hostname Airfrog accepts: a label that doesn't start
/// or end with a hyphen.
fn hostname(s: &str) -> bool {
    label(s) && !s.starts_with('-') && !s.ends_with('-')
}

/// Whether `s` is a host alias Airfrog accepts: labels separated by
/// dots, of at most `HOST_ALIAS_MAX` characters.
fn host_alias(s: &str) -> bool {
    s.len() <= airfrog_client::HOST_ALIAS_MAX && s.split('.').all(label)
}

/// An Airfrog host: a hostname, with or without .local, or an IP address,
/// each with an optional :port.
pub fn parse_host(s: &str) -> Result<String, String> {
    let host = match s.strip_prefix('[') {
        Some(rest) => match rest.split_once(']') {
            Some((ip, port))
                if port.is_empty()
                    || port
                        .strip_prefix(':')
                        .is_some_and(|p| p.parse::<u16>().is_ok()) =>
            {
                ip.parse::<std::net::Ipv6Addr>().is_ok().then_some(ip)
            }
            _ => None,
        },
        None => match s.rsplit_once(':') {
            Some((host, port)) if !host.contains(':') => {
                port.parse::<u16>().is_ok().then_some(host)
            }
            _ => Some(s),
        },
    };
    match host {
        Some(h) if h.parse::<std::net::IpAddr>().is_ok() || host_alias(h) => Ok(s.to_string()),
        _ => Err(text::args::NOT_HOST.to_string()),
    }
}

fn parse_hostname(s: &str) -> Result<String, String> {
    if hostname(s) {
        Ok(s.to_string())
    } else {
        Err(text::args::NOT_HOSTNAME.to_string())
    }
}

fn parse_host_alias(s: &str) -> Result<String, String> {
    if host_alias(s) {
        Ok(s.to_string())
    } else {
        Err(text::args::NOT_HOSTNAME.to_string())
    }
}

/// MAJOR.MINOR.PATCH, with or without a leading v.
pub(crate) fn parse_version(s: &str) -> Result<String, String> {
    let plain = s.strip_prefix('v').unwrap_or(s);
    let parts: Vec<_> = plain.split('.').collect();
    if parts.len() == 3 && parts.iter().all(|p| p.parse::<u8>().is_ok()) {
        Ok(plain.to_string())
    } else {
        Err(text::args::NOT_VERSION.to_string())
    }
}

fn parse_network_name(s: &str) -> Result<String, String> {
    let max = airfrog_client::SSID_MAX;
    if (1..=max).contains(&s.len()) {
        Ok(s.to_string())
    } else {
        Err(text::args::length_not_in(s.len(), 1, max))
    }
}

/// Why `password` isn't a WiFi password, or `None`: 0, or
/// `WIFI_PASSWORD_MIN` to `WIFI_PASSWORD_MAX` characters.
pub(crate) fn wifi_password_invalid(password: &str) -> Option<String> {
    use airfrog_client::{WIFI_PASSWORD_MAX, WIFI_PASSWORD_MIN};
    let n = password.len();
    (n != 0 && !(WIFI_PASSWORD_MIN..=WIFI_PASSWORD_MAX).contains(&n))
        .then(|| text::args::length_not_zero_or_in(n, WIFI_PASSWORD_MIN, WIFI_PASSWORD_MAX))
}

fn parse_wifi_password(s: &str) -> Result<String, String> {
    match wifi_password_invalid(s) {
        Some(reason) => Err(reason),
        None => Ok(s.to_string()),
    }
}

/// Whether `password` is an AP password: `WIFI_PASSWORD_MIN` to
/// `WIFI_PASSWORD_MAX` bytes.
pub(crate) fn ap_password_valid(password: &str) -> bool {
    use airfrog_client::{WIFI_PASSWORD_MAX, WIFI_PASSWORD_MIN};
    (WIFI_PASSWORD_MIN..=WIFI_PASSWORD_MAX).contains(&password.len())
}

fn parse_address(s: &str) -> Result<Ipv4Addr, String> {
    s.parse()
        .map_err(|_| text::args::NOT_IP_ADDRESS.to_string())
}

/// A static IP address, which can't be 0.0.0.0.
fn parse_ip_address(s: &str) -> Result<Ipv4Addr, String> {
    match parse_address(s)? {
        ip if ip.is_unspecified() => Err(text::args::NOT_IP_ADDRESS.to_string()),
        ip => Ok(ip),
    }
}

/// A subnet mask: 1 bits in one run from the top, and not 0.0.0.0.
fn parse_subnet_mask(s: &str) -> Result<Ipv4Addr, String> {
    let mask: Ipv4Addr = s
        .parse()
        .map_err(|_| text::args::NOT_SUBNET_MASK.to_string())?;
    let bits = u32::from(mask);
    if bits != 0 && bits.leading_ones() + bits.trailing_zeros() == 32 {
        Ok(mask)
    } else {
        Err(text::args::NOT_SUBNET_MASK.to_string())
    }
}

fn parse_rescan_interval(s: &str) -> Result<u32, String> {
    number(s, airfrog_client::RESCAN_MIN.into(), u32::MAX.into(), true).map(|v| v as u32)
}

fn parse_rescan_threshold(s: &str) -> Result<u16, String> {
    number(s, 1, airfrog_client::RESCAN_THRESHOLD_MAX.into(), false).map(|v| v as u16)
}

fn parse_check_interval(s: &str) -> Result<u16, String> {
    number(s, 0, u16::MAX.into(), false).map(|v| v as u16)
}

/// A boot window in milliseconds, or `automatic`.
fn parse_boot_window(s: &str) -> Result<u16, String> {
    if s.eq_ignore_ascii_case("automatic") {
        return Ok(airfrog_client::BOOT_WINDOW_AUTOMATIC);
    }
    number(s, 0, airfrog_client::BOOT_WINDOW_MAX.into(), false).map(|v| v as u16)
}
