using System.IO;
using System.Text.Json;

namespace PcCompatLauncher.Services;

// Resolves the title workspace, companion repositories and native cache.
public sealed class WorkspacePaths
{
    // Title adapter root (contains runner-manifest.json, config/, cache/, title_hooks/).
    public string CompatRoot { get; }
    // Sibling generic boxpcxs compatibility runtime root (BOXPCXS_ROOT or ../boxpcxs).
    public string BoxPcXsRoot { get; }
    // Generic mapped runner shipped under tools/runner or explicitly configured.
    public string BoxPcXsRunnerRoot { get; }
    public string IniPath { get; }
    // Game library JSON, stored beside IniPath under the existing config convention.
    public string GameLibraryPath { get; }
    // Base manifest identity used to seed the library on first run (legacy single-game config).
    public string ManifestDisplayName { get; }
    public string ManifestGameRoot { get; }
    public string? ManifestPackageId { get; }
    public string RunnerManifestPath { get; }
    public string LaunchScriptPath { get; }
    public string PlaySessionsDir { get; }
    public string RunnerBuildDir { get; }
    public string BinDir { get; }
    public string DefaultPsoCacheDir { get; }
    private string[] RequiredPlayableDlls { get; }

    private WorkspacePaths(string compatRoot)
    {
        CompatRoot = Path.GetFullPath(compatRoot);
        string projectRoot = Directory.GetParent(CompatRoot)?.FullName ?? CompatRoot;
        RunnerManifestPath = Path.Combine(CompatRoot, "runner-manifest.json");
        using JsonDocument manifest = JsonDocument.Parse(File.ReadAllText(RunnerManifestPath));
        JsonElement root = manifest.RootElement;
        if (root.GetProperty("schema_version").GetInt32() != 1)
        {
            throw new InvalidDataException($"Unsupported runner manifest schema in {RunnerManifestPath}.");
        }
        JsonElement mapped = root.GetProperty("mapped");
        string? envConfig = Environment.GetEnvironmentVariable("PC_COMPAT_CONFIG_PATH");
        string? envRuntimeRoot = Environment.GetEnvironmentVariable("PC_COMPAT_ROOT");
        IniPath = !string.IsNullOrWhiteSpace(envConfig) ? Path.GetFullPath(envConfig)
            : !string.IsNullOrWhiteSpace(envRuntimeRoot) ? Path.GetFullPath(Path.Combine(envRuntimeRoot, "config", "pc_compat_settings.ini"))
            : ResolvePath(ManifestString(mapped, "config_ini", "config/pc_compat_settings.ini"));
        string configDir = Path.GetDirectoryName(IniPath) ?? Path.Combine(CompatRoot, "config");
        GameLibraryPath = Path.Combine(configDir, "game_library.json");
        ManifestDisplayName = ManifestString(root, "name");
        string manifestGameRoot = ManifestString(mapped, "game_root");
        ManifestGameRoot = string.IsNullOrWhiteSpace(manifestGameRoot) ? string.Empty : ResolvePath(manifestGameRoot);
        string manifestPackageId = ManifestString(mapped, "package_id");
        ManifestPackageId = string.IsNullOrWhiteSpace(manifestPackageId) ? null : manifestPackageId.Trim();

        string? envBoxRoot = Environment.GetEnvironmentVariable("BOXPCXS_ROOT");
        string siblingRoot = Path.Combine(projectRoot, "boxpcxs");
        BoxPcXsRoot = !string.IsNullOrWhiteSpace(envBoxRoot) && Directory.Exists(envBoxRoot)
            ? Path.GetFullPath(envBoxRoot) : siblingRoot;
        string manifestBin = root.TryGetProperty("runtime", out JsonElement runtime)
            ? ResolvePath(ManifestString(runtime, "default_runtime_bin")) : string.Empty;
        BinDir = Directory.Exists(manifestBin) ? manifestBin : Path.Combine(BoxPcXsRoot, "bin");
        if (!Directory.Exists(BinDir)) BinDir = Path.Combine(siblingRoot, "bin");

        BoxPcXsRunnerRoot = ResolveBoxPcXsRunnerRoot(projectRoot, BoxPcXsRoot);
        if (!Directory.Exists(BinDir))
        {
            string repoRoot = Path.GetFullPath(Path.Combine(BoxPcXsRunnerRoot, "..", ".."));
            string repoBin = Path.Combine(repoRoot, "bin");
            if (Directory.Exists(repoBin))
            {
                BoxPcXsRoot = repoRoot;
                BinDir = repoBin;
            }
        }
        LaunchScriptPath = Path.Combine(BoxPcXsRunnerRoot, "mapped", "launch_mapped.ps1");
        RunnerBuildDir = ResolvePath(ManifestString(mapped, "report_dir", "build"));
        PlaySessionsDir = ResolvePath(ManifestString(mapped, "play_sessions_dir", "build/play_sessions"));
        DefaultPsoCacheDir = ResolvePath(ManifestString(mapped, "default_pso_cache_dir"));
        RequiredPlayableDlls = mapped.TryGetProperty("required_playable_dlls", out JsonElement required)
            ? required.EnumerateArray().Select(entry => entry.GetString() ?? throw new InvalidDataException("Empty required runtime DLL name.")).ToArray()
            : [];
    }

    private static string ManifestString(JsonElement element, string key, string fallback = "") =>
        element.TryGetProperty(key, out JsonElement value) ? value.GetString() ?? fallback : fallback;

    public string ResolvePath(string path) =>
        string.IsNullOrWhiteSpace(path) ? string.Empty : Path.GetFullPath(path.Trim(), CompatRoot);

    public void CheckRuntimeBeforeLaunch(bool hostedTitle) =>
        CheckRequiredRuntimeFiles(hostedTitle ? RequiredPlayableDlls.Append("boxpcxs-host.exe") : RequiredPlayableDlls);

    private void CheckRequiredRuntimeFiles(IEnumerable<string> required)
    {
        string[] missing = required.Select(name => Path.Combine(BinDir, name)).Where(path => !File.Exists(path)).ToArray();
        if (missing.Length > 0)
            throw new FileNotFoundException($"Missing required runtime files:{Environment.NewLine}{string.Join(Environment.NewLine, missing)}");
    }

    public static WorkspacePaths Discover()
    {
        string? envRoot = Environment.GetEnvironmentVariable("BOXPCXS_TITLE_ROOT");
        if (!string.IsNullOrWhiteSpace(envRoot))
        {
            return new WorkspacePaths(Path.GetFullPath(envRoot));
        }

        string? found = SearchUpwards(AppContext.BaseDirectory)
                        ?? SearchUpwards(Environment.CurrentDirectory)
                        ?? SearchSiblingTitleAdapters(AppContext.BaseDirectory)
                        ?? SearchSiblingTitleAdapters(Environment.CurrentDirectory);

        if (found is not null)
        {
            return new WorkspacePaths(found);
        }

        throw new FileNotFoundException("Unable to locate a title adapter root containing runner-manifest.json. Set BOXPCXS_TITLE_ROOT, or run the launcher from a title adapter root or its sibling compatibility checkout.");
    }

    public string GetLogsFolderToOpen()
    {
        if (Directory.Exists(PlaySessionsDir))
        {
            return PlaySessionsDir;
        }

        if (Directory.Exists(RunnerBuildDir))
        {
            return RunnerBuildDir;
        }

        Directory.CreateDirectory(PlaySessionsDir);
        return PlaySessionsDir;
    }

    private static string? SearchUpwards(string startDir)
    {
        if (string.IsNullOrWhiteSpace(startDir))
        {
            return null;
        }

        DirectoryInfo? dir = new(Path.GetFullPath(startDir));
        for (int depth = 0; depth < 12 && dir is not null; depth++)
        {
            if (IsMappedTitleRoot(dir.FullName))
            {
                return dir.FullName;
            }

            dir = dir.Parent;
        }

        return null;
    }

    // Compatibility fallback for sibling layouts: a title adapter root may sit
    // beside the boxpcxs checkout or under a project/ directory beside it.
    // Candidates are discovered generically and screened for the mapped
    // configuration this launcher consumes, so no title-specific name is
    // required. Set BOXPCXS_TITLE_ROOT to select a root explicitly.
    private static string? SearchSiblingTitleAdapters(string startDir)
    {
        if (string.IsNullOrWhiteSpace(startDir))
        {
            return null;
        }

        DirectoryInfo? dir = new(Path.GetFullPath(startDir));
        for (int depth = 0; depth < 12 && dir is not null; depth++)
        {
            // Only look beside a compatibility checkout or inside the
            // workspace's project directory. Never pick an arbitrary
            // manifest from the drive root or another user's home.
            string? siblingParent = File.Exists(Path.Combine(dir.FullName, "tools", "runner", "mapped", "launch_mapped.ps1"))
                ? dir.Parent?.FullName : null;
            foreach (string? parent in new[] { siblingParent, Path.Combine(dir.FullName, "project") })
            {
                if (parent is null || Path.GetPathRoot(parent) == parent) continue;
                string[] candidates;
                try
                {
                    candidates = Directory.GetDirectories(parent);
                }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                {
                    continue;
                }

                string? found = null;
                foreach (string candidate in candidates)
                {
                    if (IsMappedTitleRoot(candidate))
                    {
                        if (found is not null)
                            throw new InvalidDataException($"Multiple mapped titles in {parent}. Set BOXPCXS_TITLE_ROOT to select one.");
                        found = candidate;
                    }
                }
                if (found is not null) return found;
            }

            dir = dir.Parent;
        }

        return null;
    }

    private static bool IsMappedTitleRoot(string path)
    {
        string file = Path.Combine(path, "runner-manifest.json");
        if (!File.Exists(file))
        {
            return false;
        }

        try
        {
            using JsonDocument manifest = JsonDocument.Parse(File.ReadAllText(file));
            JsonElement root = manifest.RootElement;
            return root.ValueKind == JsonValueKind.Object
                   && root.TryGetProperty("schema_version", out JsonElement schema)
                   && schema.ValueKind == JsonValueKind.Number && schema.TryGetInt32(out int version) && version == 1
                   && root.TryGetProperty("mapped", out JsonElement mapped)
                   && mapped.ValueKind == JsonValueKind.Object
                   && mapped.TryGetProperty("game_root", out JsonElement game) && game.ValueKind == JsonValueKind.String
                   && !string.IsNullOrWhiteSpace(game.GetString())
                   && mapped.TryGetProperty("target_exe", out JsonElement exe) && exe.ValueKind == JsonValueKind.String
                   && !string.IsNullOrWhiteSpace(exe.GetString());
        }
        catch (Exception ex) when (ex is JsonException or IOException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    private static string ResolveBoxPcXsRunnerRoot(string projectRoot, string runtimeRoot)
    {
        string? envRoot = Environment.GetEnvironmentVariable("BOXPCXS_RUNNER_ROOT");
        if (!string.IsNullOrWhiteSpace(envRoot) && File.Exists(Path.Combine(envRoot, "mapped", "launch_mapped.ps1")))
        {
            return Path.GetFullPath(envRoot);
        }

        string mergedRunner = Path.Combine(runtimeRoot, "tools", "runner");
        if (File.Exists(Path.Combine(mergedRunner, "mapped", "launch_mapped.ps1")))
        {
            return mergedRunner;
        }

        string? fromExe = SearchUpwardsForMergedRunner(AppContext.BaseDirectory)
            ?? SearchUpwardsForMergedRunner(Environment.CurrentDirectory);
        if (fromExe is not null)
        {
            return fromExe;
        }

        string siblingRunner = Path.Combine(projectRoot, "boxpcxs-runner");
        if (File.Exists(Path.Combine(siblingRunner, "mapped", "launch_mapped.ps1")))
        {
            return siblingRunner;
        }

        throw new DirectoryNotFoundException("BoxPCXS Runner not found. Set BOXPCXS_RUNNER_ROOT, place boxpcxs/tools/runner in the compatibility checkout, or place boxpcxs-runner beside the title adapter root.");
    }

    private static string? SearchUpwardsForMergedRunner(string startDir)
    {
        if (string.IsNullOrWhiteSpace(startDir))
        {
            return null;
        }

        DirectoryInfo? dir = new(Path.GetFullPath(startDir));
        for (int depth = 0; depth < 12 && dir is not null; depth++)
        {
            string candidate = Path.Combine(dir.FullName, "tools", "runner");
            if (File.Exists(Path.Combine(candidate, "mapped", "launch_mapped.ps1")))
            {
                return candidate;
            }

            dir = dir.Parent;
        }

        return null;
    }

}
