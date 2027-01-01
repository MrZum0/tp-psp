import SwiftUI
import AppKit
import UniformTypeIdentifiers

// MARK: - Data Models (JSON contract with bundled `tp-psp` Rust engine)

struct RomInspectInfo: Codable {
    let path: String
    let format: String
    let game_id: String
    let is_twilight_princess_gc: Bool
    let region: String
    let revision: Int
    let disc_number: Int
    let title: String
    let dol_offset: UInt32
    let dol_size: UInt32
    let dol_sections: Int
    let dol_entry: UInt32
    let file_count: Int
    let dir_count: Int
    let total_payload_bytes: UInt64
    let arc_count: Int
    let ast_count: Int
    let thp_count: Int
}

struct VerifyInfo: Codable {
    let eboot_bytes: Int
    let sfo_title: String
    let memsize_enabled: Bool
    let has_icon0_png: Bool
    let has_pic1_png: Bool
    let prx_valid: Bool
    let pak_game_id: String
    let pak_entries: UInt32
    let dol_sections: UInt32
    let tex_cache_count: UInt32
}

struct ControlsConfigModel: Codable, Equatable {
    var cross: String = "A"
    var circle: String = "B"
    var square: String = "X"
    var triangle: String = "Y"
    var ltrigger: String = "L"
    var rtrigger: String = "R"
    var select: String = "Z"
    var start: String = "Start"
    var deadzone: Int = 18
    var dpad_camera: Bool = true
    var invert_cam_x: Bool = false
    var invert_cam_y: Bool = false
}

enum HardwareProfile: String, CaseIterable, Identifiable {
    case slim = "slim"
    case fat = "fat"
    case hq = "hq"

    var id: String { rawValue }

    var title: String {
        switch self {
        case .slim: return "PSP-2000 / 3000 / Go / PPSSPP"
        case .fat:  return "PSP-1000 (Fat 32 MB)"
        case .hq:   return "PPSSPP High Quality"
        }
    }

    var subtitle: String {
        switch self {
        case .slim: return "64 MB (MEMSIZE=1) • 128px DXT1/DXT3 world + 256px UI + 3D mesh LOD • Recommended"
        case .fat:  return "32 MB RAM budget • 64px DXT1/DXT3 world + 128px UI + aggressive mesh LOD"
        case .hq:   return "Emulator / Extended RAM • 256px DXT1/DXT3 world + 512px UI + lossless meshes"
        }
    }

    var badge: String {
        switch self {
        case .slim: return "RECOMMENDED"
        case .fat:  return "32 MB SAFE"
        case .hq:   return "HIGH RES"
        }
    }
}

enum DiscExportFormat: String, CaseIterable, Identifiable {
    case none = "none"
    case cso = "cso"
    case zso = "zso"
    case iso = "iso"

    var id: String { rawValue }

    var label: String {
        switch self {
        case .none: return "Folder only (PSP/GAME/TP_PSP)"
        case .cso:  return "CSO — Compressed UMD (PPSSPP / CFW)"
        case .zso:  return "ZSO — Fast LZ4 UMD (Fastest loading)"
        case .iso:  return "ISO — Uncompressed UMD"
        }
    }
}

enum AppTab: String, CaseIterable, Identifiable {
    case port = "Installer & Converter"
    case disc = "ISO / CSO / ZSO"
    case controls = "Controls Guide"
    case verify = "Verify Package"
    case about = "About & Notices"

    var id: String { rawValue }

    var icon: String {
        switch self {
        case .port: return "arrow.down.doc.fill"
        case .disc: return "opticaldisc.fill"
        case .controls: return "gamecontroller.fill"
        case .verify: return "checkmark.shield.fill"
        case .about: return "info.circle.fill"
        }
    }
}

// MARK: - View Model & Engine Bridge

@MainActor
final class PorterViewModel: ObservableObject {
    @Published var selectedTab: AppTab = .port

    // Installer state
    @Published var romPath: String = ""
    @Published var outputDir: String = ""
    @Published var profile: HardwareProfile = .slim
    @Published var decompressYaz0: Bool = true
    @Published var createZip: Bool = true
    @Published var discExportFormat: DiscExportFormat = .cso
    @Published var rebuildRuntimeFromSource: Bool = false
    @Published var allowAnyDisc: Bool = false
    @Published var isDropTargeted: Bool = false

    // Standalone PSP Disc Converter state (integrated PSP Converter.app)
    @Published var discInputPath: String = ""
    @Published var discOutputPath: String = ""
    @Published var discTargetFormat: DiscExportFormat = .cso
    @Published var discIsDropTargeted: Bool = false
    @Published var discIsRunning: Bool = false
    @Published var discLogs: [String] = []
    @Published var discStatus: String = "Drop a PSP game folder (EBOOT.PBP / PSP_GAME) or an .iso / .cso / .zso file."
    @Published var discLastOutput: String? = nil
    @Published var discLastSuccess: Bool = false

    // ROM inspection & status
    @Published var inspectInfo: RomInspectInfo? = nil
    @Published var inspectError: String? = nil
    @Published var detectedMemorySticks: [String] = []

    // Port execution
    @Published var isRunning: Bool = false
    @Published var progressValue: Double = 0.0
    @Published var statusMessage: String = "Drop a GameCube Twilight Princess ROM (.iso / .gcm / .ciso) to begin."
    @Published var logLines: [String] = []
    @Published var lastPortedDir: String? = nil
    @Published var lastZipPath: String? = nil
    @Published var lastDiscImagePath: String? = nil
    @Published var lastPortSuccess: Bool = false

    // Controls config & interactive selection
    @Published var controls = ControlsConfigModel()
    @Published var highlightedButton: String = "analog"

    // Verify tab
    @Published var verifyPath: String = ""
    @Published var verifyInfo: VerifyInfo? = nil
    @Published var verifyError: String? = nil

    let bundledToolPath: String?
    let bundledEbootPath: String?
    let hasLocalSourceCheckout: Bool

    init() {
        let fm = FileManager.default
        let resURL = Bundle.main.resourceURL
        let toolCandidates: [String] = [
            resURL?.appendingPathComponent("bin/tp-psp").path ?? "",
            (Bundle.main.bundlePath as NSString).deletingLastPathComponent + "/host-tool/target/release/tp-psp",
            fm.currentDirectoryPath + "/host-tool/target/release/tp-psp"
        ]
        self.bundledToolPath = toolCandidates.first(where: { !$0.isEmpty && fm.isExecutableFile(atPath: $0) })

        let ebootCandidates: [String] = [
            resURL?.appendingPathComponent("runtime/EBOOT.PBP").path ?? "",
            (Bundle.main.bundlePath as NSString).deletingLastPathComponent + "/psp-runtime/build/EBOOT.PBP",
            fm.currentDirectoryPath + "/psp-runtime/build/EBOOT.PBP"
        ]
        self.bundledEbootPath = ebootCandidates.first(where: { !$0.isEmpty && fm.fileExists(atPath: $0) })

        let envRepo = ProcessInfo.processInfo.environment["TP_PSP_REPO_ROOT"] ?? ""
        let repoCandidates: [String] = [
            envRepo.isEmpty ? "" : envRepo + "/psp-runtime/CMakeLists.txt",
            (Bundle.main.bundlePath as NSString).deletingLastPathComponent + "/psp-runtime/CMakeLists.txt",
            fm.currentDirectoryPath + "/psp-runtime/CMakeLists.txt"
        ]
        self.hasLocalSourceCheckout = repoCandidates.contains(where: { !$0.isEmpty && fm.fileExists(atPath: $0) })

        // Default output folder on Desktop
        let desktop = fm.urls(for: .desktopDirectory, in: .userDomainMask).first?.path ?? NSHomeDirectory()
        self.outputDir = (desktop as NSString).appendingPathComponent("TwilightPrincessPSP")
        refreshMemorySticks()
    }

    func refreshMemorySticks() {
        let fm = FileManager.default
        var found: [String] = []
        if let vols = try? fm.contentsOfDirectory(atPath: "/Volumes") {
            for v in vols {
                let full = "/Volumes/\(v)"
                let pspDir = "\(full)/PSP"
                var isDir: ObjCBool = false
                if fm.fileExists(atPath: pspDir, isDirectory: &isDir), isDir.boolValue {
                    found.append(full)
                }
            }
        }
        detectedMemorySticks = found
    }

    func chooseRomFile() {
        let panel = NSOpenPanel()
        panel.title = "Select GameCube Twilight Princess ROM"
        panel.message = "Choose a legally dumped GameCube .iso, .gcm, or .ciso image (GZ2E01 / GZ2P01 / GZ2J01)."
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        if let iso = UTType(filenameExtension: "iso"),
           let gcm = UTType(filenameExtension: "gcm"),
           let ciso = UTType(filenameExtension: "ciso") {
            panel.allowedContentTypes = [iso, gcm, ciso, .data]
        }
        if panel.runModal() == .OK, let url = panel.url {
            setRomPath(url.path)
        }
    }

    func chooseOutputFolder() {
        let panel = NSOpenPanel()
        panel.title = "Choose Destination Folder or PSP Memory Stick Root"
        panel.message = "The app will create PSP/GAME/TP_PSP inside the selected directory."
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.canCreateDirectories = true
        if panel.runModal() == .OK, let url = panel.url {
            outputDir = url.path
        }
    }

    func chooseVerifyFolder() {
        let panel = NSOpenPanel()
        panel.title = "Select TP_PSP Folder to Verify"
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        if panel.runModal() == .OK, let url = panel.url {
            verifyPath = url.path
            runVerify()
        }
    }

    func setRomPath(_ path: String) {
        romPath = path
        inspectSelectedRom()
    }

    func inspectSelectedRom() {
        inspectInfo = nil
        inspectError = nil
        guard !romPath.isEmpty else { return }
        guard let tool = bundledToolPath else {
            inspectError = "Bundled tp-psp engine not found inside application bundle."
            return
        }

        Task {
            let result = await runProcessCapture(executable: tool, args: ["inspect", romPath, "--json"])
            if result.exitCode == 0, let data = result.stdout.data(using: .utf8) {
                if let parsed = try? JSONDecoder().decode(RomInspectInfo.self, from: data) {
                    self.inspectInfo = parsed
                    self.statusMessage = parsed.is_twilight_princess_gc
                        ? "Verified GameCube Twilight Princess ROM (\(parsed.game_id) • \(parsed.region)). Ready to port!"
                        : "GameCube disc detected (\(parsed.game_id)), not a standard TP disc ID."
                } else {
                    self.inspectError = "Failed to parse ROM inspection response."
                }
            } else {
                let err = result.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.inspectError = err.isEmpty ? "Unable to inspect ROM file." : err
                self.statusMessage = "ROM validation reported an issue."
            }
        }
    }

    func generateSyntheticTestRom() {
        guard let tool = bundledToolPath else {
            inspectError = "Bundled tp-psp engine not found."
            return
        }
        let dest = (NSTemporaryDirectory() as NSString).appendingPathComponent("twilight_princess_synthetic_gz2e01.iso")
        Task {
            let res = await runProcessCapture(executable: tool, args: ["synth-rom", dest])
            if res.exitCode == 0 {
                self.logLines.append("[test] Generated clean-room synthetic GameCube GZ2E01 ISO at \(dest)")
                self.setRomPath(dest)
            } else {
                self.inspectError = res.stderr
            }
        }
    }

    func startPorting() {
        guard !isRunning else { return }
        guard let tool = bundledToolPath else {
            statusMessage = "Error: Bundled tp-psp engine missing."
            return
        }
        guard !romPath.isEmpty else {
            statusMessage = "Please select a GameCube ROM first."
            return
        }

        isRunning = true
        lastPortSuccess = false
        lastPortedDir = nil
        lastZipPath = nil
        lastDiscImagePath = nil
        progressValue = 0.12
        logLines = ["Starting native Apple Silicon Twilight Princess -> PSP conversion..."]
        statusMessage = "Converting GameCube ROM assets and swizzling PSP GU textures..."

        // Serialize custom controls.ini JSON into a temp file
        let controlsJsonPath = (NSTemporaryDirectory() as NSString).appendingPathComponent("tp_psp_controls.json")
        if let jsonData = try? JSONEncoder().encode(controls) {
            try? jsonData.write(to: URL(fileURLWithPath: controlsJsonPath))
        }

        var args: [String] = [
            "port", romPath,
            "-o", outputDir,
            "--profile", profile.rawValue,
            "--controls-json", controlsJsonPath
        ]
        if decompressYaz0 { args.append("--decompress-yaz0") }
        if allowAnyDisc { args.append("--allow-any-disc") }

        let zipTarget = (outputDir as NSString).appendingPathComponent("Twilight-Princess-PSP-\(profile.rawValue).zip")
        if createZip {
            args.append(contentsOf: ["--zip", zipTarget])
        }

        var discTarget: String? = nil
        if discExportFormat != .none {
            let path = (outputDir as NSString).appendingPathComponent("TP_PSP.\(discExportFormat.rawValue)")
            discTarget = path
            args.append(contentsOf: ["--disc-image", path])
        }

        if !rebuildRuntimeFromSource, let prebuilt = bundledEbootPath {
            args.append(contentsOf: ["--prebuilt-eboot", prebuilt])
        }

        Task { [weak self] in
            guard let self else { return }
            let res = await runProcessStreaming(executable: tool, args: args) { [weak self] line in
                Task { @MainActor in
                    guard let self else { return }
                    self.logLines.append(line)
                    if line.contains("Processing") { self.progressValue = 0.30 }
                    else if line.contains("Converted") { self.progressValue = 0.55 }
                    else if line.contains("EBOOT.PBP") { self.progressValue = 0.72 }
                    else if line.contains("Verifying") { self.progressValue = 0.80 }
                    else if line.contains("Building PSP UMD") { self.progressValue = 0.86 }
                    else if line.contains("Compressing") { self.progressValue = 0.93 }
                }
            }
            self.isRunning = false
            if res == 0 {
                let portDir = (self.outputDir as NSString).appendingPathComponent("PSP/GAME/TP_PSP")
                self.lastPortedDir = portDir
                self.lastZipPath = self.createZip ? zipTarget : nil
                self.lastDiscImagePath = discTarget
                self.lastPortSuccess = true
                self.progressValue = 1.0
                if let dt = discTarget {
                    self.statusMessage = "Success! Boot \((dt as NSString).lastPathComponent) in PPSSPP or copy PSP/GAME/TP_PSP to your PSP."
                } else {
                    self.statusMessage = "Success! Copy PSP/GAME/TP_PSP to your PSP Memory Stick or open EBOOT.PBP in PPSSPP."
                }
                self.verifyPath = portDir
                self.runVerify()
            } else {
                self.progressValue = 0.0
                self.statusMessage = "Port failed (exit code \(res)). Check the log below for details."
            }
        }
    }

    // MARK: - Integrated PSP Disc Converter (Folder / ISO / CSO / ZSO)

    func setDiscInput(_ path: String) {
        let trimmed = path.hasSuffix("/") ? String(path.dropLast()) : path
        discInputPath = trimmed
        let ext = (trimmed as NSString).pathExtension.lowercased()
        if ext == discTargetFormat.rawValue {
            discTargetFormat = (ext == "cso") ? .zso : .cso
        }
        updateDefaultDiscOutput()
        discStatus = "Ready to convert \((trimmed as NSString).lastPathComponent) to .\(discTargetFormat.rawValue.uppercased())."
    }

    func updateDefaultDiscOutput() {
        guard !discInputPath.isEmpty else { return }
        let ns = discInputPath as NSString
        let ext = ns.pathExtension.lowercased()
        let base: String
        if ["iso", "cso", "zso"].contains(ext) {
            base = ns.deletingPathExtension
        } else {
            base = discInputPath
        }
        discOutputPath = "\(base).\(discTargetFormat.rawValue)"
    }

    func chooseDiscFolder() {
        let panel = NSOpenPanel()
        panel.title = "Choose PSP Game Folder (EBOOT.PBP or PSP_GAME)"
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        if panel.runModal() == .OK, let url = panel.url {
            setDiscInput(url.path)
        }
    }

    func chooseDiscFile() {
        let panel = NSOpenPanel()
        panel.title = "Choose PSP Disc Image (.iso / .cso / .zso)"
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        if let iso = UTType(filenameExtension: "iso"),
           let cso = UTType(filenameExtension: "cso"),
           let zso = UTType(filenameExtension: "zso") {
            panel.allowedContentTypes = [iso, cso, zso, .data]
        }
        if panel.runModal() == .OK, let url = panel.url {
            setDiscInput(url.path)
        }
    }

    func chooseDiscOutputSavePath() {
        let panel = NSSavePanel()
        panel.title = "Save Converted PSP Disc Image"
        let suggested = discOutputPath.isEmpty
            ? "game.\(discTargetFormat.rawValue)"
            : (discOutputPath as NSString).lastPathComponent
        panel.nameFieldStringValue = suggested
        if panel.runModal() == .OK, let url = panel.url {
            var p = url.path
            let wantExt = ".\(discTargetFormat.rawValue)"
            if !p.lowercased().hasSuffix(wantExt) { p += wantExt }
            discOutputPath = p
        }
    }

    func startDiscConvert() {
        guard !discIsRunning, !discInputPath.isEmpty, let tool = bundledToolPath else { return }
        if discOutputPath.isEmpty { updateDefaultDiscOutput() }
        let outPath = discOutputPath
        discIsRunning = true
        discLastSuccess = false
        discLastOutput = nil
        discLogs = ["Starting multi-threaded PSP disc conversion (\(discTargetFormat.rawValue.uppercased()))..."]
        discStatus = "Converting PSP disc image..."

        Task { [weak self] in
            guard let self else { return }
            let res = await runProcessStreaming(executable: tool, args: ["disc-convert", self.discInputPath, outPath]) { [weak self] line in
                Task { @MainActor in
                    guard let self else { return }
                    self.discLogs.append(line)
                }
            }
            self.discIsRunning = false
            if res == 0 {
                self.discLastSuccess = true
                self.discLastOutput = outPath
                self.discStatus = "Done! Created \((outPath as NSString).lastPathComponent)"
            } else {
                self.discStatus = "Conversion failed (exit code \(res)). Check the log below."
            }
        }
    }

    func runVerify() {
        verifyInfo = nil
        verifyError = nil
        guard !verifyPath.isEmpty, let tool = bundledToolPath else { return }
        Task {
            let res = await runProcessCapture(executable: tool, args: ["verify", verifyPath, "--json"])
            if res.exitCode == 0, let data = res.stdout.data(using: .utf8),
               let parsed = try? JSONDecoder().decode(VerifyInfo.self, from: data) {
                self.verifyInfo = parsed
            } else {
                self.verifyError = res.stderr.isEmpty ? "Verification failed." : res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            }
        }
    }

    func revealInFinder(_ path: String) {
        NSWorkspace.shared.selectFile(nil, inFileViewerRootedAtPath: path)
    }

    private func enrichedEnvironment() -> [String: String] {
        var env = ProcessInfo.processInfo.environment
        let home = NSHomeDirectory()
        let extraPaths = [
            "\(home)/.cargo/bin",
            "\(home)/pspdev/bin",
            "/opt/homebrew/bin",
            "/usr/local/bin",
            "/usr/bin",
            "/bin"
        ]
        let existing = (env["PATH"] ?? "").split(separator: ":").map(String.init)
        var merged: [String] = []
        for p in extraPaths + existing where !p.isEmpty && !merged.contains(p) {
            merged.append(p)
        }
        env["PATH"] = merged.joined(separator: ":")
        if env["PSPDEV"] == nil {
            let candidate = "\(home)/pspdev"
            if FileManager.default.fileExists(atPath: candidate) {
                env["PSPDEV"] = candidate
            }
        }
        return env
    }

    private func runProcessCapture(executable: String, args: [String]) async -> (exitCode: Int32, stdout: String, stderr: String) {
        let env = enrichedEnvironment()
        return await withCheckedContinuation { cont in
            DispatchQueue.global(qos: .userInitiated).async {
                let proc = Process()
                proc.executableURL = URL(fileURLWithPath: executable)
                proc.arguments = args
                proc.environment = env
                let outPipe = Pipe()
                let errPipe = Pipe()
                proc.standardOutput = outPipe
                proc.standardError = errPipe
                do {
                    try proc.run()
                    proc.waitUntilExit()
                    let out = String(data: outPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                    let err = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                    cont.resume(returning: (proc.terminationStatus, out, err))
                } catch {
                    cont.resume(returning: (-1, "", error.localizedDescription))
                }
            }
        }
    }

    private func runProcessStreaming(executable: String, args: [String], onLine: @escaping @Sendable (String) -> Void) async -> Int32 {
        let env = enrichedEnvironment()
        return await withCheckedContinuation { cont in
            DispatchQueue.global(qos: .userInitiated).async {
                let proc = Process()
                proc.executableURL = URL(fileURLWithPath: executable)
                proc.arguments = args
                proc.environment = env
                let pipe = Pipe()
                proc.standardOutput = pipe
                proc.standardError = pipe
                pipe.fileHandleForReading.readabilityHandler = { handle in
                    let data = handle.availableData
                    guard !data.isEmpty, let str = String(data: data, encoding: .utf8) else { return }
                    for line in str.components(separatedBy: .newlines) where !line.isEmpty {
                        onLine(line)
                    }
                }
                do {
                    try proc.run()
                    proc.waitUntilExit()
                    pipe.fileHandleForReading.readabilityHandler = nil
                    let tail = pipe.fileHandleForReading.readDataToEndOfFile()
                    if !tail.isEmpty, let str = String(data: tail, encoding: .utf8) {
                        for line in str.components(separatedBy: .newlines) where !line.isEmpty {
                            onLine(line)
                        }
                    }
                    cont.resume(returning: proc.terminationStatus)
                } catch {
                    onLine("Error launching engine: \(error.localizedDescription)")
                    cont.resume(returning: -1)
                }
            }
        }
    }
}

// MARK: - Twilight Theme Colors

enum TwilightPalette {
    static let bgTop = Color(red: 0.06, green: 0.07, blue: 0.13)
    static let bgBottom = Color(red: 0.10, green: 0.09, blue: 0.14)
    static let card = Color.white.opacity(0.06)
    static let cardBorder = Color(red: 0.88, green: 0.72, blue: 0.32).opacity(0.28)
    static let gold = Color(red: 0.96, green: 0.80, blue: 0.34)
    static let twilightTeal = Color(red: 0.36, green: 0.82, blue: 0.86)
}

// MARK: - Main Application Entry

@main
struct TwilightPrincessPSPPorterApp: App {
    @StateObject private var vm = PorterViewModel()

    var body: some Scene {
        WindowGroup("Twilight Princess PSP Porter") {
            RootContentView(vm: vm)
                .frame(minWidth: 940, minHeight: 680)
                .preferredColorScheme(.dark)
        }
        .windowStyle(.titleBar)
        .defaultSize(width: 1040, height: 740)
    }
}

struct RootContentView: View {
    @ObservedObject var vm: PorterViewModel

    var body: some View {
        NavigationSplitView {
            VStack(alignment: .leading, spacing: 14) {
                HStack(spacing: 10) {
                    ZStack {
                        RoundedRectangle(cornerRadius: 10)
                            .fill(LinearGradient(colors: [Color(red: 0.14, green: 0.16, blue: 0.28), Color(red: 0.25, green: 0.18, blue: 0.12)], startPoint: .topLeading, endPoint: .bottomTrailing))
                            .frame(width: 40, height: 40)
                            .overlay(RoundedRectangle(cornerRadius: 10).stroke(TwilightPalette.gold.opacity(0.6), lineWidth: 1))
                        Image(systemName: "triangle.fill")
                            .foregroundStyle(TwilightPalette.gold)
                            .font(.system(size: 18))
                    }
                    VStack(alignment: .leading, spacing: 2) {
                        Text("TP-PSP Porter")
                            .font(.headline)
                            .foregroundStyle(.white)
                        Text("Apple Silicon • v0.7.7")
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                    }
                }
                .padding(.horizontal, 12)
                .padding(.top, 8)

                List(AppTab.allCases, selection: $vm.selectedTab) { tab in
                    Label(tab.rawValue, systemImage: tab.icon)
                        .tag(tab)
                        .padding(.vertical, 4)
                }
                .listStyle(.sidebar)

                Divider()

                VStack(alignment: .leading, spacing: 4) {
                    HStack(spacing: 6) {
                        Circle()
                            .fill(vm.bundledToolPath != nil ? Color.green : Color.red)
                            .frame(width: 8, height: 8)
                        Text(vm.bundledToolPath != nil ? "ARM64 Engine Ready" : "Engine Missing")
                            .font(.caption)
                    }
                    HStack(spacing: 6) {
                        Circle()
                            .fill(vm.bundledEbootPath != nil ? TwilightPalette.twilightTeal : Color.orange)
                            .frame(width: 8, height: 8)
                        Text(vm.bundledEbootPath != nil ? "EBOOT.PBP Bundled" : "Builds via PSPDEV")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                }
                .padding(.horizontal, 14)
                .padding(.bottom, 12)
            }
            .navigationSplitViewColumnWidth(min: 205, ideal: 220, max: 250)
        } detail: {
            ZStack {
                LinearGradient(colors: [TwilightPalette.bgTop, TwilightPalette.bgBottom], startPoint: .topLeading, endPoint: .bottomTrailing)
                    .ignoresSafeArea()

                switch vm.selectedTab {
                case .port:
                    InstallerConverterView(vm: vm)
                case .disc:
                    DiscConverterView(vm: vm)
                case .controls:
                    ControlsGuideView(vm: vm)
                case .verify:
                    VerifyPackageView(vm: vm)
                case .about:
                    AboutNoticesView()
                }
            }
        }
    }
}

// MARK: - Tab 1: Installer & Converter

struct InstallerConverterView: View {
    @ObservedObject var vm: PorterViewModel

    private func handleDrop(providers: [NSItemProvider]) -> Bool {
        guard let provider = providers.first else { return false }
        let viewModel = vm
        _ = provider.loadObject(ofClass: URL.self) { url, _ in
            guard let url else { return }
            let path = url.path
            Task { @MainActor in
                viewModel.setRomPath(path)
            }
        }
        return true
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                // Header
                HStack {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Port Twilight Princess to Sony PSP")
                            .font(.title.bold())
                            .foregroundStyle(.white)
                        Text("Convert your GameCube ROM (.iso / .gcm / .ciso) into a ready-to-play PSP Memory Stick package.")
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    Button {
                        vm.selectedTab = .controls
                    } label: {
                        Label("PSP Controls Guide", systemImage: "gamecontroller")
                    }
                    .buttonStyle(.bordered)
                }

                // Step 1: Drop Zone & ROM Selection
                VStack(alignment: .leading, spacing: 12) {
                    HStack {
                        Label("1. Select GameCube Twilight Princess ROM", systemImage: "opticaldisc.fill")
                            .font(.headline)
                            .foregroundStyle(TwilightPalette.gold)
                        Spacer()
                        Button("Generate Test ROM") {
                            vm.generateSyntheticTestRom()
                        }
                        .buttonStyle(.link)
                        .help("Create a clean-room synthetic GZ2E01 GameCube ISO to test the porting pipeline without a retail disc")
                    }

                    VStack(spacing: 10) {
                        Image(systemName: vm.romPath.isEmpty ? "arrow.down.circle.dotted" : "opticaldisc.fill")
                            .font(.system(size: 32))
                            .foregroundStyle(vm.isDropTargeted ? TwilightPalette.twilightTeal : TwilightPalette.gold)
                        if vm.romPath.isEmpty {
                            Text("Drag & drop your GameCube .iso, .gcm, or .ciso here")
                                .font(.headline)
                            Text("Supports NTSC-U (GZ2E01), PAL (GZ2P01), and NTSC-J (GZ2J01)")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        } else {
                            Text((vm.romPath as NSString).lastPathComponent)
                                .font(.headline)
                                .lineLimit(1)
                            Text(vm.romPath)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }
                        Button("Choose GameCube ROM…") {
                            vm.chooseRomFile()
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(TwilightPalette.gold.opacity(0.85))
                        .foregroundStyle(.black)
                    }
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 20)
                    .background(
                        RoundedRectangle(cornerRadius: 12)
                            .fill(vm.isDropTargeted ? TwilightPalette.twilightTeal.opacity(0.14) : Color.black.opacity(0.25))
                            .overlay(
                                RoundedRectangle(cornerRadius: 12)
                                    .strokeBorder(
                                        vm.isDropTargeted ? TwilightPalette.twilightTeal : TwilightPalette.cardBorder,
                                        style: StrokeStyle(lineWidth: 1.5, dash: [6, 4])
                                    )
                            )
                    )
                    .onDrop(of: [UTType.fileURL], isTargeted: $vm.isDropTargeted, perform: handleDrop)

                    if let info = vm.inspectInfo {
                        HStack(spacing: 14) {
                            Image(systemName: info.is_twilight_princess_gc ? "checkmark.seal.fill" : "exclamationmark.triangle.fill")
                                .font(.title2)
                                .foregroundStyle(info.is_twilight_princess_gc ? .green : .orange)
                            VStack(alignment: .leading, spacing: 3) {
                                Text("\(info.game_id) — \(info.title)")
                                    .font(.subheadline.bold())
                                Text("\(info.region) • Rev \(info.revision) • \(info.file_count) files (\(info.arc_count) .arc, \(info.ast_count) .ast, \(info.thp_count) .thp) • main.dol \(info.dol_sections) sections")
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                            Spacer()
                        }
                        .padding(12)
                        .background(RoundedRectangle(cornerRadius: 10).fill(Color.green.opacity(0.10)))
                    } else if let err = vm.inspectError {
                        HStack(spacing: 10) {
                            Image(systemName: "xmark.octagon.fill").foregroundStyle(.red)
                            Text(err).font(.caption).foregroundStyle(.red)
                        }
                        .padding(10)
                        .background(RoundedRectangle(cornerRadius: 10).fill(Color.red.opacity(0.12)))
                    }
                }
                .padding(16)
                .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))

                // Step 2: Destination & Profile
                HStack(alignment: .top, spacing: 16) {
                    VStack(alignment: .leading, spacing: 10) {
                        Label("2. Target PSP Hardware Profile", systemImage: "cpu.fill")
                            .font(.headline)
                            .foregroundStyle(TwilightPalette.gold)

                        ForEach(HardwareProfile.allCases) { prof in
                            Button {
                                vm.profile = prof
                            } label: {
                                HStack {
                                    Image(systemName: vm.profile == prof ? "largecircle.fill.circle" : "circle")
                                        .foregroundStyle(vm.profile == prof ? TwilightPalette.gold : .secondary)
                                    VStack(alignment: .leading, spacing: 2) {
                                        HStack {
                                            Text(prof.title).font(.subheadline.bold()).foregroundStyle(.white)
                                            Text(prof.badge)
                                                .font(.system(size: 9, weight: .bold))
                                                .padding(.horizontal, 6)
                                                .padding(.vertical, 2)
                                                .background(Capsule().fill(TwilightPalette.twilightTeal.opacity(0.22)))
                                                .foregroundStyle(TwilightPalette.twilightTeal)
                                        }
                                        Text(prof.subtitle).font(.caption2).foregroundStyle(.secondary)
                                    }
                                    Spacer()
                                }
                                .padding(10)
                                .background(
                                    RoundedRectangle(cornerRadius: 10)
                                        .fill(vm.profile == prof ? TwilightPalette.gold.opacity(0.12) : Color.black.opacity(0.20))
                                )
                                .overlay(
                                    RoundedRectangle(cornerRadius: 10)
                                        .stroke(vm.profile == prof ? TwilightPalette.gold : Color.clear, lineWidth: 1)
                                )
                            }
                            .buttonStyle(.plain)
                        }
                    }
                    .padding(16)
                    .frame(maxWidth: .infinity)
                    .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                    .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))

                    VStack(alignment: .leading, spacing: 12) {
                        Label("3. Install Destination & Options", systemImage: "sdcard.fill")
                            .font(.headline)
                            .foregroundStyle(TwilightPalette.gold)

                        HStack {
                            TextField("Output folder or PSP Memory Stick root", text: $vm.outputDir)
                                .textFieldStyle(.roundedBorder)
                            Button("Browse…") { vm.chooseOutputFolder() }
                        }

                        if !vm.detectedMemorySticks.isEmpty {
                            HStack(spacing: 6) {
                                Text("Detected PSP:").font(.caption).foregroundStyle(.secondary)
                                ForEach(vm.detectedMemorySticks, id: \.self) { vol in
                                    Button((vol as NSString).lastPathComponent) {
                                        vm.outputDir = vol
                                    }
                                    .buttonStyle(.bordered)
                                    .controlSize(.small)
                                }
                            }
                        } else {
                            HStack {
                                Text("Tip: Connect PSP in USB Mode and refresh to install directly to ms0:/").font(.caption2).foregroundStyle(.secondary)
                                Spacer()
                                Button {
                                    vm.refreshMemorySticks()
                                } label: {
                                    Image(systemName: "arrow.clockwise")
                                }
                                .buttonStyle(.borderless)
                                .help("Scan /Volumes for connected PSP Memory Sticks")
                            }
                        }

                        Divider()

                        Toggle("Pre-decompress Yaz0 archives (faster PSP loading)", isOn: $vm.decompressYaz0)
                        Toggle("Also create installable .zip archive", isOn: $vm.createZip)

                        HStack {
                            Text("UMD Disc Image:")
                                .font(.subheadline)
                            Spacer()
                            Picker("", selection: $vm.discExportFormat) {
                                ForEach(DiscExportFormat.allCases) { fmt in
                                    Text(fmt.label).tag(fmt)
                                }
                            }
                            .labelsHidden()
                            .frame(maxWidth: 260)
                        }

                        runtimeOptionRow
                        Toggle("Allow non-TP GameCube disc IDs", isOn: $vm.allowAnyDisc)
                            .font(.caption)
                    }
                    .padding(16)
                    .frame(maxWidth: .infinity)
                    .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                    .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))
                }

                // Action Bar & Progress
                VStack(alignment: .leading, spacing: 12) {
                    HStack(spacing: 14) {
                        Button {
                            vm.startPorting()
                        } label: {
                            HStack {
                                Image(systemName: vm.isRunning ? "gearshape.2.fill" : "sparkles")
                                Text(vm.isRunning ? "Porting to PSP…" : "Port Twilight Princess to PSP")
                                    .font(.headline)
                            }
                            .frame(minWidth: 260)
                            .padding(.vertical, 6)
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(TwilightPalette.gold)
                        .foregroundStyle(.black)
                        .disabled(vm.isRunning || vm.romPath.isEmpty)

                        if let ported = vm.lastPortedDir, vm.lastPortSuccess {
                            Button {
                                vm.revealInFinder(ported)
                            } label: {
                                Label("Reveal TP_PSP", systemImage: "folder.fill")
                            }
                            .buttonStyle(.bordered)
                        }

                        if let discImg = vm.lastDiscImagePath, vm.lastPortSuccess {
                            Button {
                                NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: discImg)])
                            } label: {
                                Label("Reveal \((discImg as NSString).lastPathComponent)", systemImage: "opticaldisc.fill")
                            }
                            .buttonStyle(.bordered)
                        }

                        Spacer()
                        Text(vm.statusMessage)
                            .font(.caption)
                            .foregroundStyle(vm.lastPortSuccess ? .green : .secondary)
                            .lineLimit(2)
                    }

                    if vm.isRunning || vm.progressValue > 0 {
                        ProgressView(value: vm.progressValue, total: 1.0)
                            .tint(TwilightPalette.twilightTeal)
                    }

                    if !vm.logLines.isEmpty {
                        ScrollView {
                            VStack(alignment: .leading, spacing: 3) {
                                ForEach(Array(vm.logLines.enumerated()), id: \.offset) { _, line in
                                    Text(line)
                                        .font(.system(.caption, design: .monospaced))
                                        .foregroundStyle(.white.opacity(0.86))
                                        .textSelection(.enabled)
                                }
                            }
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .padding(10)
                        }
                        .frame(height: 130)
                        .background(RoundedRectangle(cornerRadius: 8).fill(Color.black.opacity(0.45)))
                    }
                }
                .padding(16)
                .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))
            }
            .padding(24)
        }
    }

    @ViewBuilder
    private var runtimeOptionRow: some View {
        if vm.hasLocalSourceCheckout || vm.bundledEbootPath == nil {
            Toggle(
                vm.bundledEbootPath != nil
                    ? "Rebuild EBOOT.PBP from source (developer option)"
                    : "Rebuild EBOOT.PBP from source (requires PSPDEV)",
                isOn: $vm.rebuildRuntimeFromSource
            )
            .disabled(vm.bundledEbootPath == nil)
        } else {
            HStack(spacing: 6) {
                Image(systemName: "checkmark.circle.fill")
                    .foregroundStyle(.green)
                Text("Bundled v0.7.7 PSP Runtime Ready (Twilight×PS5 prompts & single D-pad, batched GU_SEND, hardware rigid-bone skinning, VFPU + single-precision & contiguous fast loading)")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
    }
}

// MARK: - Tab 2: Interactive Visual PSP Controls Guide & Remapper

struct ControlsGuideView: View {
    @ObservedObject var vm: PorterViewModel
    let gcActions = ["A", "B", "X", "Y", "L", "R", "Z", "Start"]

    var selectedDetails: (title: String, gc: String, human: String, wolf: String) {
        switch vm.highlightedButton {
        case "l":
            return ("L Trigger", vm.controls.ltrigger, "Z-Target lock-on, strafe around enemies, tap to snap camera behind Link.", "Lock-on / Midna jump prompt.")
        case "r":
            return ("R Trigger", vm.controls.rtrigger, "Raise Shield, crouch/crawl through tunnels, Shield Bash (with L + Cross).", "Slow stalk / crouch.")
        case "dpad":
            return ("D-Pad", vm.controls.dpad_camera ? "C-Stick Camera" : "GameCube D-Pad",
                    vm.controls.dpad_camera
                        ? "Rotate and pitch camera freely. Hold Select + D-Pad for original GameCube D-Pad (Minimap / Midna)."
                        : "Original GameCube D-Pad (Minimap toggle & Midna shortcuts).",
                    "Free camera orbit around Wolf Link.")
        case "analog":
            return ("Analog Nub", "Main Control Stick", "Walk, run, ride Epona, and aim Bow / Slingshot / Clawshot smoothly (deadzone \(vm.controls.deadzone)).", "Sprint, steer, and aim Wolf leaps.")
        case "cross":
            return ("Cross (×)", vm.controls.cross, "Context Action: Talk, Open Chest, Roll, Climb, Mount Epona, Side-Hop (with L).", "Dash forward / Midna Jump.")
        case "circle":
            return ("Circle (○)", vm.controls.circle, "Sword Slash, Hold & Release for Spin Attack, Put Away Item.", "Bite attack / Hold for Midna's dark energy ring.")
        case "square":
            return ("Square (□)", vm.controls.square, "Use Item equipped to GameCube X slot.", "Dig into soft ground / under gates.")
        case "triangle":
            return ("Triangle (△)", vm.controls.triangle, "Use Item equipped to GameCube Y slot.", "Activate Wolf Sense (Twilight Vision).")
        case "select":
            return ("Select", vm.controls.select, "Call Midna / hints. Hold Select + D-Pad for GameCube D-Pad; press Start + Select for FPS HUD.", "Speak with Midna / Transform menu.")
        default:
            return ("Start", vm.controls.start, "Pause menu, Item Wheel assignment, Collection screen, Save game. Start + Select toggles Perf HUD.", "Pause / Save / Map.")
        }
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                HStack {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Twilight Princess PSP — Controls Guide & Remapper")
                            .font(.title.bold())
                        Text("Click any button on the PSP below to inspect its GameCube mapping, or customize `controls.ini` before porting.")
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    Button("Reset Defaults") {
                        vm.controls = ControlsConfigModel()
                    }
                    .buttonStyle(.bordered)
                }

                // Interactive PSP Silhouette Card
                VStack(spacing: 14) {
                    ZStack {
                        // PSP Chassis
                        RoundedRectangle(cornerRadius: 48)
                            .fill(LinearGradient(colors: [Color(white: 0.16), Color(white: 0.08)], startPoint: .top, endPoint: .bottom))
                            .frame(height: 230)
                            .overlay(RoundedRectangle(cornerRadius: 48).stroke(Color.white.opacity(0.18), lineWidth: 2))

                        // Top L / R shoulder bumpers
                        HStack {
                            pspButtonPill("L • \(vm.controls.ltrigger)", id: "l", width: 110)
                            Spacer()
                            pspButtonPill("R • \(vm.controls.rtrigger)", id: "r", width: 110)
                        }
                        .padding(.horizontal, 44)
                        .offset(y: -115)

                        HStack(spacing: 24) {
                            // Left side: D-Pad + Analog Nub
                            VStack(spacing: 16) {
                                pspButtonPill(vm.controls.dpad_camera ? "D-Pad\nCamera" : "D-Pad\nGC", id: "dpad", width: 88, height: 64)
                                pspButtonPill("Analog\nMove", id: "analog", width: 66, height: 66, circle: true)
                            }
                            .frame(width: 115)

                            // Center 480x272 Screen + Select/Start
                            VStack(spacing: 10) {
                                ZStack {
                                    RoundedRectangle(cornerRadius: 8)
                                        .fill(LinearGradient(colors: [Color(red: 0.08, green: 0.14, blue: 0.22), Color(red: 0.16, green: 0.12, blue: 0.08)], startPoint: .topLeading, endPoint: .bottomTrailing))
                                        .frame(width: 310, height: 155)
                                        .overlay(RoundedRectangle(cornerRadius: 8).stroke(TwilightPalette.gold.opacity(0.45), lineWidth: 1))
                                    VStack(spacing: 6) {
                                        Text(selectedDetails.title)
                                            .font(.headline)
                                            .foregroundStyle(TwilightPalette.gold)
                                        Text("GameCube: \(selectedDetails.gc)")
                                            .font(.caption.bold())
                                            .foregroundStyle(TwilightPalette.twilightTeal)
                                        Text(selectedDetails.human)
                                            .font(.caption2)
                                            .multilineTextAlignment(.center)
                                            .foregroundStyle(.white.opacity(0.9))
                                            .padding(.horizontal, 12)
                                        Text("Wolf Link: \(selectedDetails.wolf)")
                                            .font(.caption2)
                                            .multilineTextAlignment(.center)
                                            .foregroundStyle(.secondary)
                                            .padding(.horizontal, 12)
                                    }
                                }
                                HStack(spacing: 14) {
                                    pspButtonPill("Select • \(vm.controls.select)", id: "select", width: 105, height: 24)
                                    pspButtonPill("Start • \(vm.controls.start)", id: "start", width: 105, height: 24)
                                }
                            }

                            // Right side: Face buttons diamond
                            VStack(spacing: 8) {
                                pspButtonPill("△ \(vm.controls.triangle)", id: "triangle", width: 52, height: 42, circle: true)
                                HStack(spacing: 16) {
                                    pspButtonPill("□ \(vm.controls.square)", id: "square", width: 52, height: 42, circle: true)
                                    pspButtonPill("○ \(vm.controls.circle)", id: "circle", width: 52, height: 42, circle: true)
                                }
                                pspButtonPill("× \(vm.controls.cross)", id: "cross", width: 52, height: 42, circle: true)
                            }
                            .frame(width: 130)
                        }
                        .padding(.horizontal, 26)
                    }
                    .padding(.top, 16)
                }
                .padding(16)
                .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))

                // Gameplay Tips + Live controls.ini Remapper
                HStack(alignment: .top, spacing: 16) {
                    VStack(alignment: .leading, spacing: 10) {
                        Label("Single-Stick Camera & Combat Guide", systemImage: "book.fill")
                            .font(.headline)
                            .foregroundStyle(TwilightPalette.gold)

                        tipRow("Camera Orbit", "Use the PSP D-Pad (emulates GameCube C-Stick). Tap L Trigger to instantly center behind Link.")
                        tipRow("GameCube D-Pad", "Hold Select + D-Pad directions for Minimap toggle and Midna quick actions.")
                        tipRow("Z-Target Combat", "Hold L Trigger + Analog + Cross to side-hop/backflip. Hold L + R + Cross to Shield Bash.")
                        tipRow("Wolf Link", "Triangle activates Twilight Senses; Square digs; hold Circle for Midna's dark energy ring.")
                        tipRow("PSP Perf HUD", "Press Start + Select together anytime to toggle live FPS, GX draws, and eDRAM cache telemetry.")
                        tipRow("Safe Exit", "Press the PSP HOME / PS button to exit cleanly back to XMB.")
                    }
                    .padding(16)
                    .frame(maxWidth: .infinity)
                    .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                    .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))

                    VStack(alignment: .leading, spacing: 10) {
                        Label("Customize controls.ini", systemImage: "slider.horizontal.3")
                            .font(.headline)
                            .foregroundStyle(TwilightPalette.gold)

                        Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 8) {
                            bindingPickerRow("Cross (×)", selection: $vm.controls.cross)
                            bindingPickerRow("Circle (○)", selection: $vm.controls.circle)
                            bindingPickerRow("Square (□)", selection: $vm.controls.square)
                            bindingPickerRow("Triangle (△)", selection: $vm.controls.triangle)
                            bindingPickerRow("L Trigger", selection: $vm.controls.ltrigger)
                            bindingPickerRow("R Trigger", selection: $vm.controls.rtrigger)
                            bindingPickerRow("Select", selection: $vm.controls.select)
                            bindingPickerRow("Start", selection: $vm.controls.start)
                        }

                        Divider()

                        HStack {
                            Text("Analog Deadzone: \(vm.controls.deadzone)")
                                .font(.caption)
                            Slider(value: Binding(
                                get: { Double(vm.controls.deadzone) },
                                set: { vm.controls.deadzone = Int($0) }
                            ), in: 0...48, step: 1)
                        }

                        Toggle("D-Pad controls C-Stick camera", isOn: $vm.controls.dpad_camera)
                        HStack {
                            Toggle("Invert Cam X", isOn: $vm.controls.invert_cam_x)
                            Toggle("Invert Cam Y", isOn: $vm.controls.invert_cam_y)
                        }
                    }
                    .padding(16)
                    .frame(maxWidth: .infinity)
                    .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                    .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))
                }
            }
            .padding(24)
        }
    }

    @ViewBuilder
    private func pspButtonPill(_ label: String, id: String, width: CGFloat, height: CGFloat = 28, circle: Bool = false) -> some View {
        let active = vm.highlightedButton == id
        Button {
            vm.highlightedButton = id
        } label: {
            Text(label)
                .font(.system(size: 11, weight: .semibold))
                .multilineTextAlignment(.center)
                .foregroundStyle(active ? .black : .white)
                .frame(width: width, height: height)
                .background(
                    Group {
                        if circle {
                            Circle().fill(active ? TwilightPalette.gold : Color.white.opacity(0.12))
                        } else {
                            RoundedRectangle(cornerRadius: 8).fill(active ? TwilightPalette.gold : Color.white.opacity(0.12))
                        }
                    }
                )
                .overlay(
                    Group {
                        if circle {
                            Circle().stroke(active ? Color.white : TwilightPalette.gold.opacity(0.5), lineWidth: 1.5)
                        } else {
                            RoundedRectangle(cornerRadius: 8).stroke(active ? Color.white : TwilightPalette.gold.opacity(0.5), lineWidth: 1.5)
                        }
                    }
                )
        }
        .buttonStyle(.plain)
    }

    @ViewBuilder
    private func bindingPickerRow(_ label: String, selection: Binding<String>) -> some View {
        GridRow {
            Text(label).font(.caption).frame(width: 90, alignment: .leading)
            Picker("", selection: selection) {
                ForEach(gcActions, id: \.self) { act in
                    Text("GC \(act)").tag(act)
                }
            }
            .labelsHidden()
            .frame(width: 120)
        }
    }

    @ViewBuilder
    private func tipRow(_ title: String, _ desc: String) -> some View {
        VStack(alignment: .leading, spacing: 2) {
            Text(title).font(.caption.bold()).foregroundStyle(TwilightPalette.twilightTeal)
            Text(desc).font(.caption).foregroundStyle(.secondary)
        }
    }
}

// MARK: - Tab 3: Verify Package

struct VerifyPackageView: View {
    @ObservedObject var vm: PorterViewModel

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                Text("Verify PSP Package Integrity")
                    .font(.title.bold())
                Text("Inspect any `PSP/GAME/TP_PSP` folder to confirm valid `EBOOT.PBP`, `MEMSIZE=1`, `~PSP` PRX, and converted `TPPK`/`TPDL`/`TPTX` packs.")
                    .foregroundStyle(.secondary)

                HStack {
                    TextField("Path to TP_PSP directory", text: $vm.verifyPath)
                        .textFieldStyle(.roundedBorder)
                    Button("Choose Folder…") { vm.chooseVerifyFolder() }
                    Button("Verify") { vm.runVerify() }
                        .buttonStyle(.borderedProminent)
                        .tint(TwilightPalette.gold)
                        .foregroundStyle(.black)
                        .disabled(vm.verifyPath.isEmpty)
                }

                if let v = vm.verifyInfo {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack {
                            Image(systemName: "checkmark.shield.fill").font(.title).foregroundStyle(.green)
                            Text("Package Verification PASSED").font(.headline).foregroundStyle(.green)
                        }
                        Divider()
                        checkRow("EBOOT.PBP Size", "\(v.eboot_bytes) bytes", ok: v.eboot_bytes > 0)
                        checkRow("PARAM.SFO Title", v.sfo_title, ok: !v.sfo_title.isEmpty)
                        checkRow("64 MB Large Memory (MEMSIZE=1)", v.memsize_enabled ? "Enabled" : "Disabled", ok: v.memsize_enabled)
                        checkRow("XMB Artwork (ICON0.PNG / PIC1.PNG)", "ICON0=\(v.has_icon0_png) • PIC1=\(v.has_pic1_png)", ok: v.has_icon0_png && v.has_pic1_png)
                        checkRow("PRX Executable (~PSP / ELF)", v.prx_valid ? "Valid MIPS Allegrex PRX" : "Invalid", ok: v.prx_valid)
                        checkRow("TPPK Data Archive", "Disc \(v.pak_game_id) • \(v.pak_entries) FST entries", ok: v.pak_entries > 0)
                        checkRow("TPDL main.dol Store", "\(v.dol_sections) indexed sections", ok: v.dol_sections > 0)
                        checkRow("TPTX Pre-Swizzled Texture Cache", "\(v.tex_cache_count) PSP GU textures", ok: true)
                    }
                    .padding(16)
                    .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                    .overlay(RoundedRectangle(cornerRadius: 14).stroke(Color.green.opacity(0.4), lineWidth: 1))
                } else if let err = vm.verifyError {
                    HStack {
                        Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(.red)
                        Text(err).foregroundStyle(.red)
                    }
                    .padding(14)
                    .background(RoundedRectangle(cornerRadius: 12).fill(Color.red.opacity(0.12)))
                }
            }
            .padding(24)
        }
    }

    @ViewBuilder
    private func checkRow(_ label: String, _ value: String, ok: Bool) -> some View {
        HStack {
            Image(systemName: ok ? "checkmark.circle.fill" : "xmark.circle.fill")
                .foregroundStyle(ok ? .green : .orange)
            Text(label).font(.subheadline)
            Spacer()
            Text(value).font(.system(.caption, design: .monospaced)).foregroundStyle(.secondary)
        }
    }
}

// MARK: - Tab 2: Integrated PSP Disc Converter (Folder / ISO / CSO / ZSO)

struct DiscConverterView: View {
    @ObservedObject var vm: PorterViewModel

    private func handleDiscDrop(providers: [NSItemProvider]) -> Bool {
        guard let provider = providers.first else { return false }
        let viewModel = vm
        _ = provider.loadObject(ofClass: URL.self) { url, _ in
            guard let url else { return }
            let path = url.path
            Task { @MainActor in
                viewModel.setDiscInput(path)
            }
        }
        return true
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                VStack(alignment: .leading, spacing: 4) {
                    Text("PSP Disc Converter (ISO / CSO / ZSO)")
                        .font(.title.bold())
                        .foregroundStyle(.white)
                    Text("Convert any PSP homebrew folder (EBOOT.PBP or PSP_GAME) or existing .iso / .cso / .zso into a compressed UMD image for PPSSPP & PSP CFW.")
                        .foregroundStyle(.secondary)
                }

                // Drop Zone
                VStack(alignment: .leading, spacing: 12) {
                    Label("1. Source PSP Game Folder or Disc Image", systemImage: "opticaldisc.fill")
                        .font(.headline)
                        .foregroundStyle(TwilightPalette.gold)

                    VStack(spacing: 10) {
                        Image(systemName: vm.discInputPath.isEmpty ? "tray.and.arrow.down.fill" : "opticaldisc.fill")
                            .font(.system(size: 32))
                            .foregroundStyle(vm.discIsDropTargeted ? TwilightPalette.twilightTeal : TwilightPalette.gold)
                        if vm.discInputPath.isEmpty {
                            Text("Drag & drop a PSP game folder, .iso, .cso, or .zso here")
                                .font(.headline)
                            Text("Preserves PARAM.SFO MEMSIZE=1 and packages EBOOT.PBP sibling data into UMD SYSDIR")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        } else {
                            Text((vm.discInputPath as NSString).lastPathComponent)
                                .font(.headline)
                                .lineLimit(1)
                            Text(vm.discInputPath)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }
                        HStack(spacing: 10) {
                            Button("Choose PSP Game Folder…") {
                                vm.chooseDiscFolder()
                            }
                            .buttonStyle(.borderedProminent)
                            .tint(TwilightPalette.gold.opacity(0.85))
                            .foregroundStyle(.black)

                            Button("Choose .iso / .cso / .zso…") {
                                vm.chooseDiscFile()
                            }
                            .buttonStyle(.bordered)
                        }
                    }
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 20)
                    .background(
                        RoundedRectangle(cornerRadius: 12)
                            .fill(vm.discIsDropTargeted ? TwilightPalette.twilightTeal.opacity(0.14) : Color.black.opacity(0.25))
                            .overlay(
                                RoundedRectangle(cornerRadius: 12)
                                    .strokeBorder(
                                        vm.discIsDropTargeted ? TwilightPalette.twilightTeal : TwilightPalette.cardBorder,
                                        style: StrokeStyle(lineWidth: 1.5, dash: [6, 4])
                                    )
                            )
                    )
                    .onDrop(of: [UTType.fileURL], isTargeted: $vm.discIsDropTargeted, perform: handleDiscDrop)
                }
                .padding(16)
                .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))

                // Format & Output Path
                VStack(alignment: .leading, spacing: 12) {
                    Label("2. Output Format & Destination", systemImage: "doc.zipper")
                        .font(.headline)
                        .foregroundStyle(TwilightPalette.gold)

                    HStack(spacing: 10) {
                        ForEach([DiscExportFormat.cso, .zso, .iso]) { fmt in
                            Button {
                                vm.discTargetFormat = fmt
                                vm.updateDefaultDiscOutput()
                            } label: {
                                VStack(alignment: .leading, spacing: 3) {
                                    Text(".\(fmt.rawValue.uppercased())")
                                        .font(.headline)
                                        .foregroundStyle(vm.discTargetFormat == fmt ? TwilightPalette.gold : .white)
                                    Text(fmt == .cso ? "Deflate • Smallest universal size"
                                         : fmt == .zso ? "LZ4 • Fastest PSP/PPSSPP reads"
                                         : "Raw ISO-9660 • Uncompressed")
                                        .font(.caption2)
                                        .foregroundStyle(.secondary)
                                }
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .padding(10)
                                .background(
                                    RoundedRectangle(cornerRadius: 10)
                                        .fill(vm.discTargetFormat == fmt ? TwilightPalette.gold.opacity(0.14) : Color.black.opacity(0.20))
                                )
                                .overlay(
                                    RoundedRectangle(cornerRadius: 10)
                                        .stroke(vm.discTargetFormat == fmt ? TwilightPalette.gold : Color.clear, lineWidth: 1)
                                )
                            }
                            .buttonStyle(.plain)
                        }
                    }

                    HStack {
                        TextField("Output path (.cso / .zso / .iso)", text: $vm.discOutputPath)
                            .textFieldStyle(.roundedBorder)
                        Button("Save As…") { vm.chooseDiscOutputSavePath() }
                    }
                }
                .padding(16)
                .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))

                // Run + Log
                VStack(alignment: .leading, spacing: 12) {
                    HStack(spacing: 12) {
                        Button {
                            vm.startDiscConvert()
                        } label: {
                            HStack {
                                Image(systemName: vm.discIsRunning ? "gearshape.2.fill" : "arrow.triangle.2.circlepath.circle.fill")
                                Text(vm.discIsRunning ? "Converting…" : "Convert to .\(vm.discTargetFormat.rawValue.uppercased())")
                                    .font(.headline)
                            }
                            .frame(minWidth: 210)
                            .padding(.vertical, 6)
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(TwilightPalette.gold)
                        .foregroundStyle(.black)
                        .disabled(vm.discIsRunning || vm.discInputPath.isEmpty)

                        if let outFile = vm.discLastOutput, vm.discLastSuccess {
                            Button {
                                NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: outFile)])
                            } label: {
                                Label("Reveal in Finder", systemImage: "folder.fill")
                            }
                            .buttonStyle(.bordered)
                        }

                        Spacer()
                        Text(vm.discStatus)
                            .font(.caption)
                            .foregroundStyle(vm.discLastSuccess ? .green : .secondary)
                            .lineLimit(2)
                    }

                    if !vm.discLogs.isEmpty {
                        ScrollView {
                            VStack(alignment: .leading, spacing: 3) {
                                ForEach(Array(vm.discLogs.enumerated()), id: \.offset) { _, line in
                                    Text(line)
                                        .font(.system(.caption, design: .monospaced))
                                        .foregroundStyle(.white.opacity(0.86))
                                        .textSelection(.enabled)
                                }
                            }
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .padding(10)
                        }
                        .frame(height: 130)
                        .background(RoundedRectangle(cornerRadius: 8).fill(Color.black.opacity(0.45)))
                    }
                }
                .padding(16)
                .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))
            }
            .padding(24)
        }
    }
}

// MARK: - Tab 4: About & Disclaimers

struct AboutNoticesView: View {
    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 16) {
                Text("About Twilight Princess PSP Porter")
                    .font(.title.bold())

                infoCard(
                    title: "AI Assistance Disclaimer",
                    icon: "sparkles",
                    body: "Significant portions of tp-psp — including this macOS SwiftUI application, the Linux/Windows desktop GUI, the Rust GameCube asset converter, the Rust PSP VFPU crate, and the Sony PSP Dolphin/GU backend — were developed with AI coding assistance under human direction. Full retail-ROM gameplay on physical PSP hardware and PPSSPP remains active experimental work."
                )

                infoCard(
                    title: "Commercial Asset Policy",
                    icon: "lock.shield.fill",
                    body: "This software contains zero copyrighted Nintendo code, ROM dumps, textures, models, or audio. Users must provide their own legally obtained GameCube dump of The Legend of Zelda: Twilight Princess (GZ2E01, GZ2P01, or GZ2J01)."
                )

                infoCard(
                    title: "Open-Source Reference Projects",
                    icon: "chevron.left.forwardslash.chevron.right",
                    body: "• TwilitRealm/dusklight (CC0-1.0) — Twilight Princess decompilation/port engine\n• AndrewAltimit/rust-psp (MIT) — Rust PSP SDK & vfpu_asm! inline Allegrex VFPU assembler\n• encounter/aurora (MIT) — Dolphin SDK header interfaces\n• z2442/oot-PSP — Zelda-on-PSP packaging, MEMSIZE=1, 333 MHz, & controls.ini patterns\n• shim80/dusklight-psp — Dusklight PSP eDRAM texture residency & GU state cache lessons"
                )
            }
            .padding(24)
        }
    }

    @ViewBuilder
    private func infoCard(title: String, icon: String, body: String) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Label(title, systemImage: icon)
                .font(.headline)
                .foregroundStyle(TwilightPalette.gold)
            Text(body)
                .font(.subheadline)
                .foregroundStyle(.white.opacity(0.88))
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(16)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(RoundedRectangle(cornerRadius: 14).fill(TwilightPalette.card))
        .overlay(RoundedRectangle(cornerRadius: 14).stroke(TwilightPalette.cardBorder, lineWidth: 1))
    }
}
