#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

//! Twilight Princess PSP Porter — Cross-Platform Desktop GUI (Linux, Windows, macOS)
//!
//! Powered directly by the `tp_psp` Rust conversion library with native OS file
//! dialogs (`rfd`), drag-and-drop GameCube ROM detection, hardware profile presets,
//! an interactive visual PSP Controls Guide + `controls.ini` remapper, and package
//! verification.

use eframe::egui::{
    self, Align2, Color32, CornerRadius, FontId, Frame, Margin, Pos2, Rect, RichText, Sense,
    Stroke, StrokeKind, Vec2,
};
use std::path::{Path, PathBuf};
use std::sync::{
    Arc,
    mpsc::{self, Receiver},
};
use tp_psp::builder::{
    VerificationReport, find_bundled_eboot, has_pspdev_toolchain, verify_port_directory,
};
use tp_psp::pak::{ControlsConfig, TargetProfile, render_square_app_icon_rgba};
use tp_psp::psp_disc::{DiscConvertReport, PspDiscFormat, convert_psp_disc};
use tp_psp::{InspectReport, PortOptions, PortOutcome, inspect_rom, run_full_port, synth};

// Twilight Princess dark color palette
const BG_DEEP: Color32 = Color32::from_rgb(14, 17, 29);
const BG_PANEL: Color32 = Color32::from_rgb(20, 24, 41);
const BG_CARD: Color32 = Color32::from_rgb(25, 31, 52);
const BORDER_CARD: Color32 = Color32::from_rgb(58, 72, 110);
const GOLD: Color32 = Color32::from_rgb(236, 198, 92);
const TEAL: Color32 = Color32::from_rgb(76, 214, 200);
const TEXT_MUTED: Color32 = Color32::from_rgb(156, 168, 196);
const GREEN_OK: Color32 = Color32::from_rgb(92, 214, 138);
const ORANGE_WARN: Color32 = Color32::from_rgb(245, 166, 74);
const RED_ERR: Color32 = Color32::from_rgb(240, 102, 102);

const GC_ACTIONS: [&str; 8] = ["A", "B", "X", "Y", "L", "R", "Z", "Start"];

#[derive(Clone, Copy, PartialEq, Eq)]
enum AppTab {
    Installer,
    DiscConverter,
    Controls,
    Verify,
    About,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum DiscExportChoice {
    None,
    Cso,
    Zso,
    Iso,
}

impl DiscExportChoice {
    fn label(self) -> &'static str {
        match self {
            Self::None => "Folder only (PSP/GAME/TP_PSP)",
            Self::Cso => "CSO — Compressed UMD (PPSSPP / CFW)",
            Self::Zso => "ZSO — Fast LZ4 UMD",
            Self::Iso => "ISO — Uncompressed UMD",
        }
    }
    fn ext(self) -> Option<&'static str> {
        match self {
            Self::None => None,
            Self::Cso => Some("cso"),
            Self::Zso => Some("zso"),
            Self::Iso => Some("iso"),
        }
    }
}

enum WorkerEvent {
    Log(String, f32),
    Finished(Result<PortOutcome, String>),
}

enum DiscWorkerEvent {
    Log(String),
    Finished(Result<DiscConvertReport, String>),
}

struct PorterApp {
    tab: AppTab,

    // Installer & converter state
    rom_path: String,
    output_dir: String,
    profile: TargetProfile,
    decompress_yaz0: bool,
    create_zip: bool,
    disc_export_choice: DiscExportChoice,
    rebuild_from_source: bool,
    allow_any_disc: bool,

    // Standalone PSP Disc Converter state (Folder / ISO / CSO / ZSO)
    disc_input_path: String,
    disc_output_path: String,
    disc_target_format: PspDiscFormat,
    disc_is_running: bool,
    disc_logs: Vec<String>,
    disc_status: String,
    disc_worker_rx: Option<Receiver<DiscWorkerEvent>>,
    disc_last_output: Option<PathBuf>,
    disc_last_success: bool,

    // ROM inspection & PSP storage detection
    inspect_report: Option<InspectReport>,
    inspect_error: Option<String>,
    detected_sticks: Vec<PathBuf>,
    bundled_eboot: Option<PathBuf>,
    pspdev_available: bool,

    // Background execution
    is_running: bool,
    progress: f32,
    status_message: String,
    logs: Vec<String>,
    worker_rx: Option<Receiver<WorkerEvent>>,
    last_ported_dir: Option<PathBuf>,
    last_zip_path: Option<PathBuf>,
    last_disc_image_path: Option<PathBuf>,
    last_success: bool,

    // Controls guide & remapper
    controls: ControlsConfig,
    selected_button: &'static str,

    // Package verifier
    verify_dir: String,
    verify_report: Option<VerificationReport>,
    verify_error: Option<String>,
}

impl PorterApp {
    fn new(cc: &eframe::CreationContext<'_>) -> Self {
        apply_twilight_theme(&cc.egui_ctx);

        let default_out = default_output_dir();
        let bundled_eboot = find_bundled_eboot();
        let pspdev_available = has_pspdev_toolchain();
        let detected_sticks = detect_psp_memory_sticks();

        Self {
            tab: AppTab::Installer,
            rom_path: String::new(),
            output_dir: default_out.to_string_lossy().to_string(),
            profile: TargetProfile::Slim64Mb,
            decompress_yaz0: true,
            create_zip: true,
            disc_export_choice: DiscExportChoice::Cso,
            rebuild_from_source: false,
            allow_any_disc: false,
            disc_input_path: String::new(),
            disc_output_path: String::new(),
            disc_target_format: PspDiscFormat::Cso,
            disc_is_running: false,
            disc_logs: Vec::new(),
            disc_status: "Drop a PSP game folder (EBOOT.PBP / PSP_GAME) or an .iso / .cso / .zso file."
                .to_string(),
            disc_worker_rx: None,
            disc_last_output: None,
            disc_last_success: false,
            inspect_report: None,
            inspect_error: None,
            detected_sticks,
            bundled_eboot,
            pspdev_available,
            is_running: false,
            progress: 0.0,
            status_message: "Drop a GameCube Twilight Princess ROM (.iso / .gcm / .ciso) to begin."
                .to_string(),
            logs: Vec::new(),
            worker_rx: None,
            last_ported_dir: None,
            last_zip_path: None,
            last_disc_image_path: None,
            last_success: false,
            controls: ControlsConfig::default(),
            selected_button: "analog",
            verify_dir: String::new(),
            verify_report: None,
            verify_error: None,
        }
    }

    fn set_rom_path(&mut self, path: PathBuf) {
        self.rom_path = path.to_string_lossy().to_string();
        self.inspect_report = None;
        self.inspect_error = None;
        match inspect_rom(&path) {
            Ok(rep) => {
                self.status_message = if rep.is_twilight_princess_gc {
                    format!(
                        "Verified GameCube Twilight Princess ROM ({} - {}). Ready to port!",
                        rep.game_id, rep.region
                    )
                } else {
                    format!(
                        "GameCube disc detected ({}), not a standard Twilight Princess disc ID.",
                        rep.game_id
                    )
                };
                self.inspect_report = Some(rep);
            }
            Err(e) => {
                self.inspect_error = Some(e.to_string());
                self.status_message = "Unable to inspect selected ROM.".to_string();
            }
        }
    }

    fn generate_test_rom(&mut self) {
        let dest = std::env::temp_dir().join("twilight_princess_synthetic_gz2e01.iso");
        match synth::generate_synthetic_gc_iso(&dest) {
            Ok(()) => {
                self.logs.push(format!(
                    "[test] Generated clean-room synthetic GZ2E01 GameCube ISO at {}",
                    dest.display()
                ));
                self.set_rom_path(dest);
            }
            Err(e) => {
                self.inspect_error = Some(format!("Failed to generate test ROM: {e}"));
            }
        }
    }

    fn start_port(&mut self, ctx: egui::Context) {
        if self.is_running || self.rom_path.trim().is_empty() {
            return;
        }
        let rom_path = PathBuf::from(self.rom_path.trim());
        let output_dir = PathBuf::from(self.output_dir.trim());
        let zip_output = if self.create_zip {
            Some(output_dir.join(format!(
                "Twilight-Princess-PSP-{}.zip",
                self.profile.name()
            )))
        } else {
            None
        };
        let disc_image_output = self
            .disc_export_choice
            .ext()
            .map(|ext| output_dir.join(format!("TP_PSP.{ext}")));
        let prebuilt_eboot = if !self.rebuild_from_source {
            self.bundled_eboot.clone()
        } else {
            None
        };

        let opts = PortOptions {
            rom_path,
            output_dir,
            profile: self.profile,
            max_tex_override: None,
            decompress_yaz0: self.decompress_yaz0,
            zip_output,
            disc_image_output,
            prebuilt_eboot,
            repo_root: None,
            jobs: std::thread::available_parallelism()
                .map(|n| n.get())
                .unwrap_or(4),
            allow_any_disc: self.allow_any_disc,
            controls: self.controls.clone(),
        };

        let (tx, rx) = mpsc::channel::<WorkerEvent>();
        self.worker_rx = Some(rx);
        self.is_running = true;
        self.last_success = false;
        self.last_ported_dir = None;
        self.last_zip_path = None;
        self.last_disc_image_path = None;
        self.progress = 0.08;
        self.logs = vec!["Starting Twilight Princess -> Sony PSP conversion...".to_string()];
        self.status_message = "Converting GameCube assets and swizzling PSP GU textures...".into();

        std::thread::spawn(move || {
            let mut step_prog = 0.12f32;
            let res = run_full_port(&opts, |line| {
                if line.contains("Processing") {
                    step_prog = 0.35;
                } else if line.contains("Converted") {
                    step_prog = 0.65;
                } else if line.contains("EBOOT.PBP") {
                    step_prog = 0.82;
                } else if line.contains("Verifying") {
                    step_prog = 0.92;
                } else if line.contains("Port complete") {
                    step_prog = 1.0;
                }
                let _ = tx.send(WorkerEvent::Log(line.to_string(), step_prog));
                ctx.request_repaint();
            });
            let _ = tx.send(WorkerEvent::Finished(res.map_err(|e| format!("{e:#}"))));
            ctx.request_repaint();
        });
    }

    fn poll_worker(&mut self) {
        let mut done_event = None;
        if let Some(rx) = &self.worker_rx {
            while let Ok(ev) = rx.try_recv() {
                match ev {
                    WorkerEvent::Log(line, prog) => {
                        self.logs.push(line);
                        self.progress = self.progress.max(prog);
                    }
                    WorkerEvent::Finished(res) => {
                        done_event = Some(res);
                    }
                }
            }
        }
        if let Some(res) = done_event {
            self.is_running = false;
            self.worker_rx = None;
            match res {
                Ok(outcome) => {
                    self.progress = 1.0;
                    self.last_success = true;
                    self.verify_dir = outcome.port_dir.to_string_lossy().to_string();
                    self.verify_report = Some(outcome.verification.clone());
                    self.verify_error = None;
                    self.last_ported_dir = Some(outcome.port_dir);
                    self.last_zip_path = outcome.zip_path;
                    self.last_disc_image_path = outcome.disc_image_path;
                    self.status_message =
                        "Success! Launch TP_PSP.cso/.zso in PPSSPP or copy PSP/GAME/TP_PSP to your PSP."
                            .to_string();
                }
                Err(err) => {
                    self.progress = 0.0;
                    self.last_success = false;
                    self.logs.push(format!("ERROR: {err}"));
                    self.status_message = format!("Port failed: {err}");
                }
            }
        }
    }

    fn set_disc_input(&mut self, path: PathBuf) {
        let ext = path
            .extension()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_ascii_lowercase();
        if ext == self.disc_target_format.ext() {
            self.disc_target_format = if ext == "cso" {
                PspDiscFormat::Zso
            } else {
                PspDiscFormat::Cso
            };
        }
        self.disc_input_path = path.to_string_lossy().to_string();
        self.update_default_disc_output();
        self.disc_status = format!(
            "Ready to convert {} to .{}",
            path.file_name()
                .map(|s| s.to_string_lossy().into_owned())
                .unwrap_or_else(|| self.disc_input_path.clone()),
            self.disc_target_format.ext().to_uppercase()
        );
    }

    fn update_default_disc_output(&mut self) {
        let inp = PathBuf::from(self.disc_input_path.trim());
        if inp.as_os_str().is_empty() {
            return;
        }
        let ext = inp
            .extension()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_ascii_lowercase();
        let out = if matches!(ext.as_str(), "iso" | "cso" | "zso") {
            inp.with_extension(self.disc_target_format.ext())
        } else {
            PathBuf::from(format!(
                "{}.{}",
                inp.to_string_lossy().trim_end_matches(['/', '\\']),
                self.disc_target_format.ext()
            ))
        };
        self.disc_output_path = out.to_string_lossy().to_string();
    }

    fn start_disc_convert(&mut self, ctx: egui::Context) {
        if self.disc_is_running || self.disc_input_path.trim().is_empty() {
            return;
        }
        if self.disc_output_path.trim().is_empty() {
            self.update_default_disc_output();
        }
        let input = PathBuf::from(self.disc_input_path.trim());
        let output = PathBuf::from(self.disc_output_path.trim());

        let (tx, rx) = mpsc::channel::<DiscWorkerEvent>();
        self.disc_worker_rx = Some(rx);
        self.disc_is_running = true;
        self.disc_last_success = false;
        self.disc_last_output = None;
        self.disc_logs = vec![format!(
            "Converting {} -> {}...",
            input.display(),
            output.display()
        )];
        self.disc_status = "Converting PSP disc image across all CPU cores...".to_string();

        std::thread::spawn(move || {
            let res = convert_psp_disc(&input, &output, |line| {
                let _ = tx.send(DiscWorkerEvent::Log(line.to_string()));
                ctx.request_repaint();
            });
            let _ = tx.send(DiscWorkerEvent::Finished(res.map_err(|e| format!("{e:#}"))));
            ctx.request_repaint();
        });
    }

    fn poll_disc_worker(&mut self) {
        let mut done = None;
        if let Some(rx) = &self.disc_worker_rx {
            while let Ok(ev) = rx.try_recv() {
                match ev {
                    DiscWorkerEvent::Log(line) => self.disc_logs.push(line),
                    DiscWorkerEvent::Finished(res) => done = Some(res),
                }
            }
        }
        if let Some(res) = done {
            self.disc_is_running = false;
            self.disc_worker_rx = None;
            match res {
                Ok(rep) => {
                    self.disc_last_success = true;
                    self.disc_status = format!(
                        "Done! {} ({:.2} MiB)",
                        rep.output.display(),
                        rep.output_bytes as f64 / (1024.0 * 1024.0)
                    );
                    self.disc_last_output = Some(rep.output);
                }
                Err(err) => {
                    self.disc_last_success = false;
                    self.disc_logs.push(format!("ERROR: {err}"));
                    self.disc_status = format!("Conversion failed: {err}");
                }
            }
        }
    }

    fn run_verify(&mut self) {
        self.verify_report = None;
        self.verify_error = None;
        let p = PathBuf::from(self.verify_dir.trim());
        if p.as_os_str().is_empty() {
            return;
        }
        match verify_port_directory(&p) {
            Ok(rep) => self.verify_report = Some(rep),
            Err(e) => self.verify_error = Some(format!("{e:#}")),
        }
    }
}

impl eframe::App for PorterApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.poll_worker();
        self.poll_disc_worker();

        // Handle OS-level file drag-and-drop anywhere on the window
        let dropped: Vec<PathBuf> = ctx.input(|i| {
            i.raw
                .dropped_files
                .iter()
                .filter_map(|f| f.path.clone())
                .collect()
        });
        if let Some(first) = dropped.first() {
            let ext = first
                .extension()
                .and_then(|s| s.to_str())
                .unwrap_or("")
                .to_ascii_lowercase();
            if self.tab == AppTab::DiscConverter || first.is_dir() || matches!(ext.as_str(), "cso" | "zso") {
                self.tab = AppTab::DiscConverter;
                self.set_disc_input(first.clone());
            } else {
                self.tab = AppTab::Installer;
                self.set_rom_path(first.clone());
            }
        }

        // Left navigation sidebar
        egui::SidePanel::left("sidebar")
            .resizable(false)
            .exact_width(228.0)
            .frame(
                Frame::NONE
                    .fill(BG_PANEL)
                    .inner_margin(Margin::symmetric(14, 16)),
            )
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.label(RichText::new("▲").size(24.0).color(GOLD));
                    ui.vertical(|ui| {
                        ui.label(
                            RichText::new("Twilight Princess")
                                .strong()
                                .size(16.0)
                                .color(Color32::WHITE),
                        );
                        ui.label(RichText::new("PSP Porter").size(12.0).color(GOLD));
                    });
                });

                ui.add_space(16.0);
                ui.separator();
                ui.add_space(10.0);

                nav_button(ui, &mut self.tab, AppTab::Installer, "Installer & Converter");
                ui.add_space(4.0);
                nav_button(ui, &mut self.tab, AppTab::DiscConverter, "ISO / CSO / ZSO");
                ui.add_space(4.0);
                nav_button(ui, &mut self.tab, AppTab::Controls, "PSP Controls Guide");
                ui.add_space(4.0);
                nav_button(ui, &mut self.tab, AppTab::Verify, "Verify Package");
                ui.add_space(4.0);
                nav_button(ui, &mut self.tab, AppTab::About, "About & Disclaimers");

                ui.with_layout(egui::Layout::bottom_up(egui::Align::LEFT), |ui| {
                    ui.add_space(4.0);
                    card_frame().show(ui, |ui| {
                        ui.label(
                            RichText::new(format!(
                                "OS: {} ({})",
                                std::env::consts::OS,
                                std::env::consts::ARCH
                            ))
                            .size(11.0)
                            .color(TEXT_MUTED),
                        );
                        let (eboot_label, eboot_col) = if self.bundled_eboot.is_some() {
                            ("● Bundled EBOOT.PBP Ready", GREEN_OK)
                        } else if self.pspdev_available {
                            ("● PSPDEV Toolchain Ready", TEAL)
                        } else {
                            ("● Supply EBOOT or PSPDEV", ORANGE_WARN)
                        };
                        ui.label(RichText::new(eboot_label).size(11.0).color(eboot_col));
                        ui.label(
                            RichText::new("AI-Assisted Experimental Port")
                                .size(10.5)
                                .color(TEXT_MUTED),
                        );
                    });
                });
            });

        // Main content area
        egui::CentralPanel::default()
            .frame(
                Frame::NONE
                    .fill(BG_DEEP)
                    .inner_margin(Margin::symmetric(24, 20)),
            )
            .show(ctx, |ui| {
                egui::ScrollArea::vertical()
                    .auto_shrink([false, false])
                    .show(ui, |ui| match self.tab {
                        AppTab::Installer => self.ui_installer(ui, ctx),
                        AppTab::DiscConverter => self.ui_disc_converter(ui, ctx),
                        AppTab::Controls => self.ui_controls(ui),
                        AppTab::Verify => self.ui_verify(ui),
                        AppTab::About => self.ui_about(ui),
                    });
            });
    }
}

impl PorterApp {
    fn ui_installer(&mut self, ui: &mut egui::Ui, ctx: &egui::Context) {
        ui.horizontal(|ui| {
            ui.vertical(|ui| {
                ui.label(
                    RichText::new("Port Twilight Princess to Sony PSP")
                        .size(24.0)
                        .strong()
                        .color(Color32::WHITE),
                );
                ui.label(
                    RichText::new(
                        "Convert your GameCube ROM (.iso / .gcm / .ciso) into a ready-to-play PSP Memory Stick package.",
                    )
                    .color(TEXT_MUTED),
                );
            });
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                if ui.button("Open PSP Controls Guide").clicked() {
                    self.tab = AppTab::Controls;
                }
            });
        });

        ui.add_space(16.0);

        // Step 1: ROM Picker + Drag-and-Drop Zone
        card_frame().show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(
                    RichText::new("1. Select GameCube Twilight Princess ROM")
                        .strong()
                        .size(15.0)
                        .color(GOLD),
                );
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if ui
                        .button("Generate Synthetic Test ROM")
                        .on_hover_text(
                            "Creates a clean-room synthetic GZ2E01 GameCube ISO to test the pipeline without a retail disc",
                        )
                        .clicked()
                    {
                        self.generate_test_rom();
                    }
                });
            });

            ui.add_space(8.0);
            let hovering = ctx.input(|i| !i.raw.hovered_files.is_empty());
            Frame::NONE
                .fill(if hovering {
                    Color32::from_rgba_unmultiplied(76, 214, 200, 32)
                } else {
                    Color32::from_rgb(15, 19, 34)
                })
                .corner_radius(CornerRadius::same(10))
                .stroke(Stroke::new(
                    1.5_f32,
                    if hovering { TEAL } else { BORDER_CARD },
                ))
                .inner_margin(Margin::symmetric(16, 18))
                .show(ui, |ui| {
                    ui.vertical_centered(|ui| {
                        if self.rom_path.is_empty() {
                            ui.label(
                                RichText::new("Drag & drop your GameCube .iso, .gcm, or .ciso here")
                                    .size(15.0)
                                    .strong()
                                    .color(Color32::WHITE),
                            );
                            ui.label(
                                RichText::new(
                                    "Supports NTSC-U (GZ2E01), PAL (GZ2P01), and NTSC-J (GZ2J01)",
                                )
                                .size(12.0)
                                .color(TEXT_MUTED),
                            );
                        } else {
                            let fname = Path::new(&self.rom_path)
                                .file_name()
                                .map(|s| s.to_string_lossy().to_string())
                                .unwrap_or_else(|| self.rom_path.clone());
                            ui.label(RichText::new(fname).size(15.0).strong().color(GOLD));
                            ui.label(RichText::new(&self.rom_path).size(11.5).color(TEXT_MUTED));
                        }
                        ui.add_space(10.0);
                        if accent_button(ui, "Choose GameCube ROM...").clicked() {
                            if let Some(path) = rfd::FileDialog::new()
                                .set_title("Select GameCube Twilight Princess ROM")
                                .add_filter("GameCube Disc Image", &["iso", "gcm", "ciso"])
                                .pick_file()
                            {
                                self.set_rom_path(path);
                            }
                        }
                    });
                });

            if let Some(rep) = &self.inspect_report {
                ui.add_space(8.0);
                let col = if rep.is_twilight_princess_gc {
                    GREEN_OK
                } else {
                    ORANGE_WARN
                };
                Frame::NONE
                    .fill(Color32::from_rgb(18, 32, 38))
                    .corner_radius(CornerRadius::same(8))
                    .stroke(Stroke::new(1.0_f32, col))
                    .inner_margin(Margin::same(10))
                    .show(ui, |ui| {
                        ui.label(
                            RichText::new(format!("{} — {}", rep.game_id, rep.title))
                                .strong()
                                .color(col),
                        );
                        ui.label(
                            RichText::new(format!(
                                "{} • Rev {} • {} files ({} .arc, {} .ast, {} .thp) • main.dol {} sections ({:.2} MiB payload)",
                                rep.region,
                                rep.revision,
                                rep.file_count,
                                rep.arc_count,
                                rep.ast_count,
                                rep.thp_count,
                                rep.dol_sections,
                                rep.total_payload_bytes as f64 / (1024.0 * 1024.0)
                            ))
                            .size(12.0)
                            .color(TEXT_MUTED),
                        );
                    });
            }
            if let Some(err) = &self.inspect_error {
                ui.add_space(6.0);
                ui.label(RichText::new(format!("Error: {err}")).color(RED_ERR));
            }
        });

        ui.add_space(14.0);

        // Step 2: Target Hardware Profile
        card_frame().show(ui, |ui| {
            ui.label(
                RichText::new("2. Target PSP Hardware Profile")
                    .strong()
                    .size(15.0)
                    .color(GOLD),
            );
            ui.add_space(8.0);
            ui.columns(3, |cols| {
                profile_card(
                    &mut cols[0],
                    &mut self.profile,
                    TargetProfile::Slim64Mb,
                    "PSP Slim / 3000 / Go / PPSSPP",
                    "64 MiB • 128px DXT1/DXT3 world + 256px UI + mesh LOD • Recommended",
                );
                profile_card(
                    &mut cols[1],
                    &mut self.profile,
                    TargetProfile::Fat32Mb,
                    "PSP-1000 (Fat 32 MiB)",
                    "32 MiB • 64px DXT1/DXT3 world + 128px UI + aggressive mesh LOD",
                );
                profile_card(
                    &mut cols[2],
                    &mut self.profile,
                    TargetProfile::HighQuality,
                    "PPSSPP High Quality",
                    "64 MiB+ • 256px DXT1/DXT3 world + 512px UI + lossless meshes",
                );
            });
        });

        ui.add_space(14.0);

        // Step 3: Destination & Build Options
        card_frame().show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(
                    RichText::new("3. Output Destination & Options")
                        .strong()
                        .size(15.0)
                        .color(GOLD),
                );
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if ui.button("Rescan PSP Memory Sticks").clicked() {
                        self.detected_sticks = detect_psp_memory_sticks();
                    }
                });
            });
            ui.add_space(8.0);

            ui.horizontal(|ui| {
                ui.add(
                    egui::TextEdit::singleline(&mut self.output_dir)
                        .desired_width(ui.available_width() - 120.0),
                );
                if ui.button("Browse Folder...").clicked() {
                    if let Some(dir) = rfd::FileDialog::new()
                        .set_title("Choose Destination Folder or PSP Memory Stick Root")
                        .pick_folder()
                    {
                        self.output_dir = dir.to_string_lossy().to_string();
                    }
                }
            });

            if !self.detected_sticks.is_empty() {
                ui.add_space(6.0);
                ui.horizontal_wrapped(|ui| {
                    ui.label(
                        RichText::new("Detected PSP Memory Sticks:")
                            .size(12.0)
                            .color(TEAL),
                    );
                    for stick in self.detected_sticks.clone() {
                        let label = format!("Install directly to {}", stick.display());
                        if ui.small_button(label).clicked() {
                            self.output_dir = stick.to_string_lossy().to_string();
                        }
                    }
                });
            }

            ui.add_space(10.0);
            ui.checkbox(
                &mut self.decompress_yaz0,
                "Pre-decompress Yaz0 archives on host (faster PSP loading, larger Memory Stick usage)",
            );
            ui.checkbox(
                &mut self.create_zip,
                "Also export an installable TP_PSP .zip archive",
            );
            ui.horizontal(|ui| {
                ui.label("UMD Disc Image:");
                egui::ComboBox::from_id_salt("port_disc_export_fmt")
                    .selected_text(self.disc_export_choice.label())
                    .width(290.0)
                    .show_ui(ui, |ui| {
                        for opt in [
                            DiscExportChoice::None,
                            DiscExportChoice::Cso,
                            DiscExportChoice::Zso,
                            DiscExportChoice::Iso,
                        ] {
                            ui.selectable_value(&mut self.disc_export_choice, opt, opt.label());
                        }
                    });
            });
            if self.bundled_eboot.is_some() {
                if tp_psp::builder::locate_repo_root(None).is_ok() {
                    ui.checkbox(
                        &mut self.rebuild_from_source,
                        "Rebuild EBOOT.PBP from source (developer option)",
                    );
                } else {
                    self.rebuild_from_source = false;
                    ui.label(
                        RichText::new("✓ Bundled v0.7.7 PSP Runtime Ready (Twilight×PS5 prompts & single D-pad, batched GU_SEND, hardware rigid-bone skinning, VFPU + single-precision & contiguous fast loading)")
                            .small()
                            .color(GREEN_OK),
                    );
                }
            }
            ui.checkbox(
                &mut self.allow_any_disc,
                "Allow non-standard GameCube disc IDs (testing / ROM hacks)",
            );
        });

        ui.add_space(14.0);

        // Step 4: Execute + Progress + Log
        card_frame().show(ui, |ui| {
            ui.horizontal(|ui| {
                let can_start = !self.is_running && !self.rom_path.trim().is_empty();
                ui.add_enabled_ui(can_start, |ui| {
                    let btn_label = if self.is_running {
                        "Porting to PSP..."
                    } else {
                        "Port & Install to PSP"
                    };
                    if accent_button(ui, btn_label).clicked() {
                        self.start_port(ctx.clone());
                    }
                });

                if let Some(ported) = self.last_ported_dir.clone() {
                    if self.last_success && ui.button("Open TP_PSP Folder").clicked() {
                        open_in_file_manager(&ported);
                    }
                }
                if let Some(dp) = self.last_disc_image_path.clone() {
                    if self.last_success {
                        if let Some(parent) = dp.parent() {
                            if ui.button("Open Disc Image Folder").clicked() {
                                open_in_file_manager(parent);
                            }
                        }
                    }
                }
                if let Some(zp) = self.last_zip_path.clone() {
                    if self.last_success {
                        if let Some(parent) = zp.parent() {
                            if ui.button("Open ZIP Folder").clicked() {
                                open_in_file_manager(parent);
                            }
                        }
                    }
                }
            });

            ui.add_space(8.0);
            ui.label(
                RichText::new(&self.status_message).color(if self.last_success {
                    GREEN_OK
                } else {
                    TEXT_MUTED
                }),
            );

            if self.is_running || self.progress > 0.0 {
                ui.add_space(6.0);
                ui.add(
                    egui::ProgressBar::new(self.progress)
                        .show_percentage()
                        .animate(self.is_running),
                );
            }

            if !self.logs.is_empty() {
                ui.add_space(8.0);
                Frame::NONE
                    .fill(Color32::from_rgb(10, 13, 24))
                    .corner_radius(CornerRadius::same(8))
                    .inner_margin(Margin::same(10))
                    .show(ui, |ui| {
                        egui::ScrollArea::vertical()
                            .max_height(150.0)
                            .stick_to_bottom(true)
                            .show(ui, |ui| {
                                for line in &self.logs {
                                    ui.label(
                                        RichText::new(line)
                                            .monospace()
                                            .size(11.5)
                                            .color(Color32::from_rgb(218, 226, 244)),
                                    );
                                }
                            });
                    });
            }
        });
    }

    fn ui_disc_converter(&mut self, ui: &mut egui::Ui, ctx: &egui::Context) {
        ui.label(
            RichText::new("PSP Disc Converter (ISO / CSO / ZSO)")
                .size(24.0)
                .strong()
                .color(Color32::WHITE),
        );
        ui.label(
            RichText::new(
                "Convert any PSP game folder (EBOOT.PBP or PSP_GAME) or existing .iso / .cso / .zso into a UMD disc image for PPSSPP & PSP CFW.",
            )
            .color(TEXT_MUTED),
        );
        ui.add_space(16.0);

        // Source drop zone
        card_frame().show(ui, |ui| {
            ui.label(
                RichText::new("1. Source PSP Game Folder or Disc Image")
                    .strong()
                    .size(15.0)
                    .color(GOLD),
            );
            ui.add_space(8.0);
            let hovering = ctx.input(|i| !i.raw.hovered_files.is_empty());
            Frame::NONE
                .fill(if hovering {
                    Color32::from_rgba_unmultiplied(76, 214, 200, 32)
                } else {
                    Color32::from_rgb(15, 19, 34)
                })
                .corner_radius(CornerRadius::same(10))
                .stroke(Stroke::new(
                    1.5_f32,
                    if hovering { TEAL } else { BORDER_CARD },
                ))
                .inner_margin(Margin::symmetric(16, 18))
                .show(ui, |ui| {
                    ui.vertical_centered(|ui| {
                        if self.disc_input_path.is_empty() {
                            ui.label(
                                RichText::new("Drag & drop a PSP game folder, .iso, .cso, or .zso here")
                                    .size(15.0)
                                    .strong()
                                    .color(Color32::WHITE),
                            );
                            ui.label(
                                RichText::new(
                                    "Preserves PARAM.SFO MEMSIZE=1 and packs sibling data next to EBOOT.BIN",
                                )
                                .size(12.0)
                                .color(TEXT_MUTED),
                            );
                        } else {
                            let fname = Path::new(&self.disc_input_path)
                                .file_name()
                                .map(|s| s.to_string_lossy().to_string())
                                .unwrap_or_else(|| self.disc_input_path.clone());
                            ui.label(RichText::new(fname).size(15.0).strong().color(GOLD));
                            ui.label(
                                RichText::new(&self.disc_input_path)
                                    .size(11.5)
                                    .color(TEXT_MUTED),
                            );
                        }
                        ui.add_space(10.0);
                        ui.horizontal(|ui| {
                            if accent_button(ui, "Choose PSP Game Folder...").clicked() {
                                if let Some(dir) = rfd::FileDialog::new()
                                    .set_title("Choose PSP Game Folder (EBOOT.PBP or PSP_GAME)")
                                    .pick_folder()
                                {
                                    self.set_disc_input(dir);
                                }
                            }
                            if ui.button("Choose .iso / .cso / .zso...").clicked() {
                                if let Some(file) = rfd::FileDialog::new()
                                    .set_title("Choose PSP Disc Image")
                                    .add_filter("PSP Disc Image", &["iso", "cso", "zso"])
                                    .pick_file()
                                {
                                    self.set_disc_input(file);
                                }
                            }
                        });
                    });
                });
        });

        ui.add_space(14.0);

        // Format + Output Path
        card_frame().show(ui, |ui| {
            ui.label(
                RichText::new("2. Output Format & Destination")
                    .strong()
                    .size(15.0)
                    .color(GOLD),
            );
            ui.add_space(8.0);
            ui.horizontal(|ui| {
                for (fmt, title) in [
                    (PspDiscFormat::Cso, ".CSO (Deflate — Smallest Universal)"),
                    (PspDiscFormat::Zso, ".ZSO (LZ4 — Fastest Reads)"),
                    (PspDiscFormat::Iso, ".ISO (Uncompressed UMD)"),
                ] {
                    if ui
                        .selectable_label(self.disc_target_format == fmt, title)
                        .clicked()
                    {
                        self.disc_target_format = fmt;
                        self.update_default_disc_output();
                    }
                }
            });
            ui.add_space(8.0);
            ui.horizontal(|ui| {
                ui.add(
                    egui::TextEdit::singleline(&mut self.disc_output_path)
                        .hint_text("Output .cso / .zso / .iso path...")
                        .desired_width(ui.available_width() - 120.0),
                );
                if ui.button("Save As...").clicked() {
                    let ext = self.disc_target_format.ext();
                    if let Some(mut dest) = rfd::FileDialog::new()
                        .set_title("Save Converted PSP Disc Image")
                        .add_filter("PSP Disc Image", &[ext])
                        .save_file()
                    {
                        if dest.extension().and_then(|s| s.to_str()).map(|s| s.to_ascii_lowercase()).as_deref() != Some(ext) {
                            dest.set_extension(ext);
                        }
                        self.disc_output_path = dest.to_string_lossy().to_string();
                    }
                }
            });
        });

        ui.add_space(14.0);

        // Convert Button & Logs
        card_frame().show(ui, |ui| {
            ui.horizontal(|ui| {
                let can_run = !self.disc_is_running && !self.disc_input_path.trim().is_empty();
                ui.add_enabled_ui(can_run, |ui| {
                    let lbl = if self.disc_is_running {
                        "Converting..."
                    } else {
                        "Convert PSP Disc Image"
                    };
                    if accent_button(ui, lbl).clicked() {
                        self.start_disc_convert(ctx.clone());
                    }
                });
                if let Some(out) = self.disc_last_output.clone() {
                    if self.disc_last_success {
                        if let Some(parent) = out.parent() {
                            if ui.button("Open Output Folder").clicked() {
                                open_in_file_manager(parent);
                            }
                        }
                    }
                }
            });
            ui.add_space(6.0);
            ui.label(
                RichText::new(&self.disc_status).color(if self.disc_last_success {
                    GREEN_OK
                } else {
                    TEXT_MUTED
                }),
            );
            if !self.disc_logs.is_empty() {
                ui.add_space(8.0);
                Frame::NONE
                    .fill(Color32::from_rgb(10, 13, 24))
                    .corner_radius(CornerRadius::same(8))
                    .inner_margin(Margin::same(10))
                    .show(ui, |ui| {
                        egui::ScrollArea::vertical()
                            .max_height(150.0)
                            .stick_to_bottom(true)
                            .show(ui, |ui| {
                                for line in &self.disc_logs {
                                    ui.label(
                                        RichText::new(line)
                                            .monospace()
                                            .size(11.5)
                                            .color(Color32::from_rgb(218, 226, 244)),
                                    );
                                }
                            });
                    });
            }
        });
    }

    fn ui_controls(&mut self, ui: &mut egui::Ui) {
        ui.horizontal(|ui| {
            ui.vertical(|ui| {
                ui.label(
                    RichText::new("Twilight Princess PSP — Controls Guide & Remapper")
                        .size(24.0)
                        .strong()
                        .color(Color32::WHITE),
                );
                ui.label(
                    RichText::new(
                        "Click any button on the Sony PSP diagram below to inspect its Human Link & Wolf Link functions, or customize controls.ini.",
                    )
                    .color(TEXT_MUTED),
                );
            });
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                if ui.button("Reset Defaults").clicked() {
                    self.controls = ControlsConfig::default();
                }
            });
        });

        ui.add_space(16.0);

        // Interactive Visual Sony PSP Controller Diagram
        card_frame().show(ui, |ui| {
            let desired = Vec2::new(ui.available_width().min(780.0), 255.0);
            let (rect, response) = ui.allocate_exact_size(desired, Sense::click());
            let painter = ui.painter_at(rect);

            let cx = rect.center().x;
            let cy = rect.center().y;
            let body_w = (rect.width() - 20.0).min(700.0);
            let body_h = 210.0;
            let body = Rect::from_center_size(Pos2::new(cx, cy + 8.0), Vec2::new(body_w, body_h));

            // L & R shoulder trigger hitboxes
            let l_rect = Rect::from_min_size(
                Pos2::new(body.left() + 26.0, body.top() - 16.0),
                Vec2::new(108.0, 22.0),
            );
            let r_rect = Rect::from_min_size(
                Pos2::new(body.right() - 134.0, body.top() - 16.0),
                Vec2::new(108.0, 22.0),
            );

            // PSP main chassis silhouette
            painter.rect_filled(body, CornerRadius::same(92), Color32::from_rgb(16, 19, 30));
            painter.rect_stroke(
                body,
                CornerRadius::same(92),
                Stroke::new(2.0_f32, Color32::from_rgb(92, 108, 148)),
                StrokeKind::Inside,
            );

            // Center 16:9 PSP Screen
            let screen = Rect::from_center_size(Pos2::new(cx, cy + 2.0), Vec2::new(330.0, 152.0));
            painter.rect_filled(screen, CornerRadius::same(8), Color32::from_rgb(18, 28, 46));
            painter.rect_stroke(
                screen,
                CornerRadius::same(8),
                Stroke::new(1.5_f32, TEAL),
                StrokeKind::Inside,
            );

            let (sel_title, sel_gc, sel_human, sel_wolf) = self.selected_button_details();
            painter.text(
                Pos2::new(screen.center().x, screen.top() + 22.0),
                Align2::CENTER_CENTER,
                "TWILIGHT PRINCESS • PSP 480×272",
                FontId::proportional(11.0),
                TEAL,
            );
            painter.text(
                Pos2::new(screen.center().x, screen.center().y - 12.0),
                Align2::CENTER_CENTER,
                sel_title,
                FontId::proportional(20.0),
                GOLD,
            );
            painter.text(
                Pos2::new(screen.center().x, screen.center().y + 18.0),
                Align2::CENTER_CENTER,
                format!("Mapped to GameCube: {sel_gc}"),
                FontId::proportional(13.0),
                Color32::WHITE,
            );
            painter.text(
                Pos2::new(screen.center().x, screen.bottom() - 18.0),
                Align2::CENTER_CENTER,
                "Click any PSP button to inspect",
                FontId::proportional(10.5),
                TEXT_MUTED,
            );

            // Interactive hit regions (id, shape rect, label, accent)
            let dpad_rect = Rect::from_center_size(
                Pos2::new(body.left() + 92.0, cy - 16.0),
                Vec2::new(72.0, 72.0),
            );
            let analog_rect = Rect::from_center_size(
                Pos2::new(body.left() + 92.0, cy + 58.0),
                Vec2::new(48.0, 48.0),
            );
            let face_cx = body.right() - 92.0;
            let face_cy = cy + 6.0;
            let tri_rect =
                Rect::from_center_size(Pos2::new(face_cx, face_cy - 34.0), Vec2::new(32.0, 32.0));
            let cir_rect =
                Rect::from_center_size(Pos2::new(face_cx + 34.0, face_cy), Vec2::new(32.0, 32.0));
            let crs_rect =
                Rect::from_center_size(Pos2::new(face_cx, face_cy + 34.0), Vec2::new(32.0, 32.0));
            let sq_rect =
                Rect::from_center_size(Pos2::new(face_cx - 34.0, face_cy), Vec2::new(32.0, 32.0));

            let select_rect = Rect::from_center_size(
                Pos2::new(cx - 86.0, body.bottom() - 18.0),
                Vec2::new(72.0, 20.0),
            );
            let start_rect = Rect::from_center_size(
                Pos2::new(cx + 86.0, body.bottom() - 18.0),
                Vec2::new(72.0, 20.0),
            );

            let clickable: [(&'static str, Rect, &str, Color32, bool); 10] = [
                ("l", l_rect, "L TRIGGER", GOLD, false),
                ("r", r_rect, "R TRIGGER", GOLD, false),
                ("dpad", dpad_rect, "D-PAD", TEAL, false),
                ("analog", analog_rect, "NUB", GOLD, true),
                ("triangle", tri_rect, "△", Color32::from_rgb(90, 214, 150), true),
                ("circle", cir_rect, "○", Color32::from_rgb(245, 114, 114), true),
                ("cross", crs_rect, "×", Color32::from_rgb(104, 184, 255), true),
                ("square", sq_rect, "□", Color32::from_rgb(228, 132, 224), true),
                ("select", select_rect, "SELECT", TEXT_MUTED, false),
                ("start", start_rect, "START", TEXT_MUTED, false),
            ];

            if response.clicked() {
                if let Some(pos) = response.interact_pointer_pos() {
                    for (id, r, _, _, _) in clickable {
                        if r.contains(pos) {
                            self.selected_button = id;
                            break;
                        }
                    }
                }
            }

            for (id, r, lbl, accent, is_circle) in clickable {
                let active = self.selected_button == id;
                let fill = if active {
                    GOLD
                } else {
                    Color32::from_rgb(38, 44, 68)
                };
                let stroke = Stroke::new(if active { 2.0_f32 } else { 1.2_f32 }, accent);
                if is_circle {
                    painter.circle_filled(r.center(), r.width() * 0.5, fill);
                    painter.circle_stroke(r.center(), r.width() * 0.5, stroke);
                } else {
                    painter.rect_filled(r, CornerRadius::same(8), fill);
                    painter.rect_stroke(r, CornerRadius::same(8), stroke, StrokeKind::Inside);
                }
                painter.text(
                    r.center(),
                    Align2::CENTER_CENTER,
                    lbl,
                    FontId::proportional(if is_circle && lbl.len() <= 3 { 15.0 } else { 11.0 }),
                    if active { Color32::BLACK } else { accent },
                );
            }

            // HOME label pill (non-remappable system button)
            let home_rect = Rect::from_center_size(
                Pos2::new(cx, body.bottom() - 18.0),
                Vec2::new(66.0, 20.0),
            );
            painter.rect_filled(home_rect, CornerRadius::same(8), Color32::from_rgb(28, 32, 48));
            painter.text(
                home_rect.center(),
                Align2::CENTER_CENTER,
                "HOME",
                FontId::proportional(10.0),
                TEXT_MUTED,
            );

            ui.add_space(10.0);
            Frame::NONE
                .fill(Color32::from_rgb(16, 20, 36))
                .corner_radius(CornerRadius::same(8))
                .inner_margin(Margin::same(12))
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(sel_title).strong().size(15.0).color(GOLD));
                        ui.label(
                            RichText::new(format!("→ GameCube {sel_gc}"))
                                .strong()
                                .color(TEAL),
                        );
                    });
                    ui.add_space(4.0);
                    ui.label(format!("Human Link: {sel_human}"));
                    ui.label(RichText::new(format!("Wolf Link / Midna: {sel_wolf}")).color(TEXT_MUTED));
                });
        });

        ui.add_space(14.0);

        // Two-column layout: Gameplay Mastery Guide + Live controls.ini Remapper
        ui.columns(2, |cols| {
            card_frame().show(&mut cols[0], |ui| {
                ui.label(
                    RichText::new("Playing on a Single-Stick PSP")
                        .strong()
                        .size(15.0)
                        .color(GOLD),
                );
                ui.add_space(6.0);
                tip_row(
                    ui,
                    "Free Camera Orbit",
                    "Use the PSP D-Pad (mapped to the GameCube C-Stick) to rotate & pitch the camera smoothly.",
                );
                tip_row(
                    ui,
                    "Instant Snap-Behind",
                    "Tap L Trigger with no enemy nearby to immediately center the camera behind Link.",
                );
                tip_row(
                    ui,
                    "GameCube D-Pad (Minimap / Midna)",
                    "Hold Select + press any D-Pad direction to send original GameCube D-Pad inputs.",
                );
                tip_row(
                    ui,
                    "Combat & Hidden Skills",
                    "Hold L to lock-on; L + Analog + Cross side-hops; Hold Circle for Spin Attack; L + R + Cross Shield Bashes.",
                );
                tip_row(
                    ui,
                    "Wolf Link & Midna",
                    "Triangle activates Wolf Sense; Square digs; Circle bites/dark energy ring; L + Cross performs Midna Jump.",
                );
                tip_row(
                    ui,
                    "Live PSP Performance HUD",
                    "Press Start + Select together in-game to toggle FPS, GX draw calls, vertex count, and eDRAM telemetry.",
                );
                tip_row(
                    ui,
                    "Safe Exit to XMB",
                    "Press the PSP HOME / PS button to exit cleanly without corrupting Memory Stick saves.",
                );
            });

            card_frame().show(&mut cols[1], |ui| {
                ui.label(
                    RichText::new("Customize controls.ini")
                        .strong()
                        .size(15.0)
                        .color(GOLD),
                );
                ui.label(
                    RichText::new("Saved automatically into TP_PSP/controls.ini when porting.")
                        .size(11.5)
                        .color(TEXT_MUTED),
                );
                ui.add_space(8.0);

                egui::Grid::new("controls_grid")
                    .num_columns(2)
                    .spacing([16.0, 6.0])
                    .show(ui, |ui| {
                        remap_row(ui, "Cross (×)", "cb_cross", &mut self.controls.cross);
                        remap_row(ui, "Circle (○)", "cb_circle", &mut self.controls.circle);
                        remap_row(ui, "Square (□)", "cb_square", &mut self.controls.square);
                        remap_row(ui, "Triangle (△)", "cb_tri", &mut self.controls.triangle);
                        remap_row(ui, "L Trigger", "cb_l", &mut self.controls.ltrigger);
                        remap_row(ui, "R Trigger", "cb_r", &mut self.controls.rtrigger);
                        remap_row(ui, "Select", "cb_sel", &mut self.controls.select);
                        remap_row(ui, "Start", "cb_start", &mut self.controls.start);
                    });

                ui.add_space(10.0);
                ui.separator();
                ui.add_space(6.0);
                ui.checkbox(
                    &mut self.controls.dpad_camera,
                    "Map D-Pad to C-Stick Camera (hold Select + D-Pad for GC D-Pad)",
                );
                ui.checkbox(&mut self.controls.invert_cam_x, "Invert Camera X Axis");
                ui.checkbox(&mut self.controls.invert_cam_y, "Invert Camera Y Axis");
                ui.horizontal(|ui| {
                    ui.label("Analog Nub Deadzone:");
                    ui.add(egui::Slider::new(&mut self.controls.deadzone, 0..=64));
                });
            });
        });
    }

    fn selected_button_details(&self) -> (&'static str, String, String, String) {
        match self.selected_button {
            "l" => (
                "L Trigger",
                self.controls.ltrigger.clone(),
                "Z-Target lock-on, strafe enemies, tap to center camera behind Link.".into(),
                "Lock-on / Midna jump prompt.".into(),
            ),
            "r" => (
                "R Trigger",
                self.controls.rtrigger.clone(),
                "Raise Shield, crouch/crawl, Shield Bash (with L + Cross).".into(),
                "Slow stalk / crouch.".into(),
            ),
            "dpad" => (
                "D-Pad",
                if self.controls.dpad_camera {
                    "C-Stick Camera".into()
                } else {
                    "GameCube D-Pad".into()
                },
                if self.controls.dpad_camera {
                    "Rotate and pitch camera freely. Hold Select + D-Pad for GameCube D-Pad (Minimap/Midna).".into()
                } else {
                    "Original GameCube D-Pad (Minimap toggle & Midna advice).".into()
                },
                "Free camera orbit around Wolf Link.".into(),
            ),
            "analog" => (
                "Analog Nub",
                "Main Control Stick".into(),
                format!(
                    "Walk, run, ride Epona, aim Bow/Slingshot/Clawshot smoothly (deadzone {}).",
                    self.controls.deadzone
                ),
                "Sprint, steer, and aim leaps.".into(),
            ),
            "cross" => (
                "Cross (×)",
                self.controls.cross.clone(),
                "Context Action: Talk, Open Chest, Roll, Climb, Mount Epona, Side-Hop.".into(),
                "Dash forward / Midna Jump.".into(),
            ),
            "circle" => (
                "Circle (○)",
                self.controls.circle.clone(),
                "Sword Slash, Hold & Release for Spin Attack, Put Away Item.".into(),
                "Bite attack / Hold for Midna dark energy ring.".into(),
            ),
            "square" => (
                "Square (□)",
                self.controls.square.clone(),
                "Use Item equipped to GameCube X slot.".into(),
                "Dig into soft ground / under gates.".into(),
            ),
            "triangle" => (
                "Triangle (△)",
                self.controls.triangle.clone(),
                "Use Item equipped to GameCube Y slot.".into(),
                "Activate Wolf Sense (Twilight Vision).".into(),
            ),
            "select" => (
                "Select",
                self.controls.select.clone(),
                "Call Midna / hints. Hold Select + D-Pad for GC D-Pad; Start + Select toggles FPS HUD.".into(),
                "Speak with Midna / Transform menu.".into(),
            ),
            _ => (
                "Start",
                self.controls.start.clone(),
                "Pause menu, Item Wheel, Collection screen, Save game. Start + Select toggles HUD.".into(),
                "Pause / Save / Map.".into(),
            ),
        }
    }

    fn ui_verify(&mut self, ui: &mut egui::Ui) {
        ui.label(
            RichText::new("Verify Generated PSP Port Package")
                .size(24.0)
                .strong()
                .color(Color32::WHITE),
        );
        ui.label(
            RichText::new(
                "Validate EBOOT.PBP (PARAM.SFO MEMSIZE=1, ~PSP PRX, ICON0/PIC1) and TPPK / TPDL / TPTX data packs.",
            )
            .color(TEXT_MUTED),
        );
        ui.add_space(14.0);

        card_frame().show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.add(
                    egui::TextEdit::singleline(&mut self.verify_dir)
                        .hint_text("Path to PSP/GAME/TP_PSP folder...")
                        .desired_width(ui.available_width() - 210.0),
                );
                if ui.button("Browse...").clicked() {
                    if let Some(dir) = rfd::FileDialog::new()
                        .set_title("Select TP_PSP Folder to Verify")
                        .pick_folder()
                    {
                        self.verify_dir = dir.to_string_lossy().to_string();
                        self.run_verify();
                    }
                }
                if accent_button(ui, "Verify Now").clicked() {
                    self.run_verify();
                }
            });
        });

        ui.add_space(12.0);
        if let Some(rep) = &self.verify_report {
            card_frame().show(ui, |ui| {
                ui.label(
                    RichText::new("Verification Passed")
                        .strong()
                        .size(16.0)
                        .color(GREEN_OK),
                );
                ui.add_space(8.0);
                verify_row(ui, true, "EBOOT.PBP Size", &format!("{} bytes", rep.eboot_bytes));
                verify_row(ui, rep.memsize_enabled, "PARAM.SFO MEMSIZE=1 (64 MiB)", &rep.sfo_title);
                verify_row(ui, rep.prx_valid, "Sony PSP ~PSP PRX Executable", "Valid ELF/PRX header");
                verify_row(
                    ui,
                    rep.has_icon0_png && rep.has_pic1_png,
                    "XMB Artwork (ICON0.PNG & PIC1.PNG)",
                    if rep.has_icon0_png && rep.has_pic1_png {
                        "Embedded"
                    } else {
                        "Missing"
                    },
                );
                verify_row(
                    ui,
                    true,
                    "TPPK Archive (tp_data.pak)",
                    &format!("{} • {} FST entries", rep.pak_game_id, rep.pak_entries),
                );
                verify_row(
                    ui,
                    true,
                    "TPDL Streaming DOL Store",
                    &format!("{} sections", rep.dol_sections),
                );
                verify_row(
                    ui,
                    true,
                    "TPTX Pre-Swizzled GU Textures",
                    &format!("{} textures", rep.tex_cache_count),
                );
            });
        } else if let Some(err) = &self.verify_error {
            card_frame().show(ui, |ui| {
                ui.label(RichText::new(format!("Verification failed: {err}")).color(RED_ERR));
            });
        }
    }

    fn ui_about(&self, ui: &mut egui::Ui) {
        ui.label(
            RichText::new("Twilight Princess PSP Porter")
                .size(24.0)
                .strong()
                .color(Color32::WHITE),
        );
        ui.label(
            RichText::new("v0.7.7 • Cross-Platform Desktop GUI (Linux, Windows, macOS) • MIT License")
                .color(GOLD),
        );
        ui.add_space(14.0);

        card_frame().show(ui, |ui| {
            ui.label(
                RichText::new("AI Assistance Disclaimer")
                    .strong()
                    .size(15.0)
                    .color(ORANGE_WARN),
            );
            ui.add_space(4.0);
            ui.label(
                "Significant portions of this project — including the desktop GUI applications, Rust host asset-conversion pipeline, Rust Allegrex VFPU acceleration crate, Sony PSP Dolphin/GU backend, packaging scripts, and documentation — were designed and written with AI coding assistance (Google Antigravity / Gemini) under human direction. While unit tests, the synthetic GameCube ROM pipeline, Rust mipsel-sony-psp VFPU code generation, and Dusklight core cross-compilation into EBOOT.PBP have been built and verified, full retail-ROM playthrough behavior on physical Sony PSP hardware and PPSSPP has not yet been certified end-to-end.",
            );
        });

        ui.add_space(12.0);
        card_frame().show(ui, |ui| {
            ui.label(
                RichText::new("Commercial Asset Policy")
                    .strong()
                    .size(15.0)
                    .color(TEAL),
            );
            ui.add_space(4.0);
            ui.label(
                "This software contains zero copyrighted Nintendo assets, ROM dumps, or official artwork. Users must provide their own legally obtained GameCube disc image (.iso / .gcm / .ciso) of The Legend of Zelda: Twilight Princess. All application and XMB icons are procedurally generated clean-room graphics.",
            );
        });

        ui.add_space(12.0);
        card_frame().show(ui, |ui| {
            ui.label(
                RichText::new("Reference Projects & Credits")
                    .strong()
                    .size(15.0)
                    .color(GOLD),
            );
            ui.add_space(4.0);
            ui.label("• TwilitRealm/dusklight — GameCube Twilight Princess C++23 port engine (fetched separately)");
            ui.label("• AndrewAltimit/rust-psp — Sony PSP Rust SDK & Allegrex vfpu_asm! macro");
            ui.label("• z2442/oot-PSP — Zelda-on-PSP deployment, MEMSIZE=1, 333 MHz, and controls.ini conventions");
            ui.label("• shim80/dusklight-psp — Dusklight-on-PSP architecture lessons (-fsigned-char, GU state cache, eDRAM texture residency)");
            ui.label("• GitHub Repository: https://github.com/MrZum0/tp-psp");
        });
    }
}

fn apply_twilight_theme(ctx: &egui::Context) {
    let mut visuals = egui::Visuals::dark();
    visuals.panel_fill = BG_DEEP;
    visuals.window_fill = BG_PANEL;
    visuals.extreme_bg_color = Color32::from_rgb(10, 13, 24);
    visuals.widgets.inactive.bg_fill = Color32::from_rgb(34, 42, 68);
    visuals.widgets.hovered.bg_fill = Color32::from_rgb(48, 60, 96);
    visuals.widgets.active.bg_fill = Color32::from_rgb(64, 78, 122);
    visuals.selection.bg_fill = Color32::from_rgb(66, 98, 124);
    ctx.set_visuals(visuals);
}

fn card_frame() -> Frame {
    Frame::NONE
        .fill(BG_CARD)
        .corner_radius(CornerRadius::same(12))
        .stroke(Stroke::new(1.0_f32, BORDER_CARD))
        .inner_margin(Margin::same(14))
}

fn nav_button(ui: &mut egui::Ui, current: &mut AppTab, target: AppTab, label: &str) {
    let selected = *current == target;
    let btn = egui::Button::new(
        RichText::new(label)
            .size(13.5)
            .color(if selected { Color32::BLACK } else { Color32::WHITE })
            .strong(),
    )
    .fill(if selected { GOLD } else { Color32::TRANSPARENT })
    .corner_radius(CornerRadius::same(8))
    .min_size(Vec2::new(ui.available_width(), 34.0));
    if ui.add(btn).clicked() {
        *current = target;
    }
}

fn accent_button(ui: &mut egui::Ui, label: &str) -> egui::Response {
    ui.add(
        egui::Button::new(RichText::new(label).strong().color(Color32::BLACK))
            .fill(GOLD)
            .corner_radius(CornerRadius::same(8))
            .min_size(Vec2::new(0.0, 30.0)),
    )
}

fn profile_card(
    ui: &mut egui::Ui,
    selected: &mut TargetProfile,
    value: TargetProfile,
    title: &str,
    desc: &str,
) {
    let is_sel = *selected == value;
    let resp = Frame::NONE
        .fill(if is_sel {
            Color32::from_rgba_unmultiplied(236, 198, 92, 34)
        } else {
            Color32::from_rgb(17, 21, 36)
        })
        .corner_radius(CornerRadius::same(10))
        .stroke(Stroke::new(
            if is_sel { 2.0_f32 } else { 1.0_f32 },
            if is_sel { GOLD } else { BORDER_CARD },
        ))
        .inner_margin(Margin::same(10))
        .show(ui, |ui| {
            ui.set_min_height(66.0);
            ui.label(
                RichText::new(title)
                    .strong()
                    .size(12.5)
                    .color(if is_sel { GOLD } else { Color32::WHITE }),
            );
            ui.add_space(4.0);
            ui.label(RichText::new(desc).size(11.0).color(TEXT_MUTED));
        })
        .response
        .interact(Sense::click());
    if resp.clicked() {
        *selected = value;
    }
}

fn tip_row(ui: &mut egui::Ui, title: &str, body: &str) {
    ui.label(RichText::new(title).strong().size(12.5).color(TEAL));
    ui.label(RichText::new(body).size(11.5).color(TEXT_MUTED));
    ui.add_space(6.0);
}

fn remap_row(ui: &mut egui::Ui, label: &str, id_salt: &str, val: &mut String) {
    ui.label(RichText::new(label).size(12.5).color(Color32::WHITE));
    egui::ComboBox::from_id_salt(id_salt)
        .selected_text(format!("GC {val}"))
        .width(120.0)
        .show_ui(ui, |ui| {
            for act in GC_ACTIONS {
                ui.selectable_value(val, act.to_string(), format!("GC {act}"));
            }
        });
    ui.end_row();
}

fn verify_row(ui: &mut egui::Ui, ok: bool, title: &str, value: &str) {
    ui.horizontal(|ui| {
        ui.label(
            RichText::new(if ok { "✔" } else { "✖" })
                .strong()
                .color(if ok { GREEN_OK } else { RED_ERR }),
        );
        ui.label(RichText::new(title).strong().color(Color32::WHITE));
        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
            ui.label(RichText::new(value).color(TEXT_MUTED));
        });
    });
    ui.add_space(4.0);
}

fn default_output_dir() -> PathBuf {
    let home = std::env::var_os("HOME")
        .or_else(|| std::env::var_os("USERPROFILE"))
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("."));
    let desktop = home.join("Desktop");
    if desktop.is_dir() {
        desktop.join("TwilightPrincessPSP")
    } else {
        home.join("TwilightPrincessPSP")
    }
}

fn detect_psp_memory_sticks() -> Vec<PathBuf> {
    let mut found = Vec::new();
    #[cfg(target_os = "macos")]
    {
        if let Ok(rd) = std::fs::read_dir("/Volumes") {
            for entry in rd.flatten() {
                let p = entry.path();
                if p.join("PSP").is_dir() {
                    found.push(p);
                }
            }
        }
    }
    #[cfg(target_os = "linux")]
    {
        let user = std::env::var("USER").unwrap_or_default();
        let roots = [
            PathBuf::from("/mnt"),
            PathBuf::from("/media"),
            PathBuf::from(format!("/media/{user}")),
            PathBuf::from(format!("/run/media/{user}")),
        ];
        for root in roots {
            if let Ok(rd) = std::fs::read_dir(root) {
                for entry in rd.flatten() {
                    let p = entry.path();
                    if p.join("PSP").is_dir() && !found.contains(&p) {
                        found.push(p);
                    }
                }
            }
        }
    }
    #[cfg(target_os = "windows")]
    {
        for letter in b'D'..=b'Z' {
            let p = PathBuf::from(format!("{}:\\", letter as char));
            if p.join("PSP").is_dir() {
                found.push(p);
            }
        }
    }
    found
}

fn open_in_file_manager(path: &Path) {
    #[cfg(target_os = "macos")]
    {
        let _ = std::process::Command::new("open").arg(path).spawn();
    }
    #[cfg(target_os = "linux")]
    {
        let _ = std::process::Command::new("xdg-open").arg(path).spawn();
    }
    #[cfg(target_os = "windows")]
    {
        let _ = std::process::Command::new("explorer").arg(path).spawn();
    }
}

fn main() -> eframe::Result<()> {
    let icon_rgba = render_square_app_icon_rgba(64);
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([1120.0, 760.0])
            .with_min_inner_size([920.0, 640.0])
            .with_title("Twilight Princess PSP Porter")
            .with_icon(Arc::new(egui::IconData {
                rgba: icon_rgba,
                width: 64,
                height: 64,
            })),
        ..Default::default()
    };
    eframe::run_native(
        "Twilight Princess PSP Porter",
        options,
        Box::new(|cc| Ok(Box::new(PorterApp::new(cc)))),
    )
}
