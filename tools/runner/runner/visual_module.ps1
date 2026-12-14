# Live entry for the single explicitly reviewed project-owned module.
# Not sourced by the default runner or -VisualStartup -DryRun.
function Invoke-VisualOwnedModule {
    param(
        [Parameter(Mandatory)][string]$PrivateBin,
        [Parameter(Mandatory)][string]$ModulePath
    )

    $profile = 'owned-startup-smoke-v1'
    $moduleName = 'boxpcxs-owned-startup-smoke.dll'
    $moduleSha = '4BB73243FF8B0EEEFBE2D79A735AE0D995735404709314630D3350D77937265E'
    $moduleBytes = 182784
    $buildSealName = 'RECEIPTS_SHA256.txt'
    $buildSealSha = '7ABB063E345803AEAA92B5FF6DE7D6B55841B2B47487DE2876335001CC9A55CB'
    $marker = 'BOXPCXS_OWNED_STARTUP_SMOKE_PASS'
    if ($ModulePath -notmatch '\A[A-Za-z]:\\' -or -not [IO.Path]::IsPathFullyQualified($ModulePath) -or
        [IO.Path]::GetFileName($ModulePath) -cne $moduleName -or [IO.Path]::GetFullPath($ModulePath) -ine $ModulePath) {
        throw "-VisualModule must be the absolute path to the reviewed project-owned $moduleName."
    }
    if ($moduleSha -cnotmatch '\A[0-9A-F]{64}\z' -or $moduleBytes -le 0 -or $buildSealSha -cnotmatch '\A[0-9A-F]{64}\z') {
        throw 'The project-owned module has no reviewed binary/build seal yet; refusing launch.'
    }

    # Reviewed visual bundle: only these exact images may be in the host's DLL load directory.
    $images = [ordered]@{
        'AcpHal.dll'                      = @(486912,  '2F4D33C604BB1A6D3DD60AB64ED139A8618D801C8117A69C034A6B9D634778B2')
        'amd_fidelityfx_dx12.dll'         = @(6675664, '12A5081257EC95B0B53AD51B4A87FB3C03F97FE0BBB59F9496968F8D50EF93A6')
        'amd_fidelityfx_loader_xbox.dll'  = @(461824,  '10982AF9F6780D64FBEB10811AC25AF8A4AD91C22B889BF642A3772875C573ED')
        'amd_fidelityfx_upscaler_xbox.dll'= @(130560,  '435421BC74911090C20C96ACEAC530E6AB3929DC52C50280246ED37015ADB108')
        'boxpcxs-host.exe'                = @(247808,  '05977DE498B5B28C389CF67F37B26D6C03F73450E8CA8E4A8D95F9C953977DCC')
        'chad.dll'                        = @(252928,  'A7A5AB1F6D0ED09F409C5834C53E4FB031183B1CB72BA0267EFC75444EFFA6FD')
        'd3d12_xs.dll'                    = @(6849536, 'A6745AC2778FF233C1A9D3B14E606F2782EA82745F035F61543067ED69E567D5')
        'GameInput.dll'                   = @(258048,  '8C9EE87B8A62CAA0AACD73FCCAF180CB5B1B49B34091221CE144058446D46988')
        'xapu.dll'                        = @(368640,  '1BFAF38FE1596CC8301881A80FED59DE65967940039F56318984B5430B768B2C')
        'XAudio2_9.dll'                   = @(160256,  'E592EC1B53B1737563EB9C998633EA06CD4319D1F5F75A9954B19751E9A1FB7E')
        'XboxBvhBuilder.dll'              = @(120832,  'E5A630701B48FA1DAFE5C7B8B851E70F001863AF0E2703C3C1A41FE4796C0362')
        'XCRDAPI.dll'                     = @(639488,  'C34C36754930607D7CD87A1CAD192270F5C8E0C0BE5692C8980B5738931002CF')
        'xg_xs.dll'                       = @(472064,  'AEA170E5B6AF847E3E93D2651D9080E6A54E85354FB02047B8BD3A98EED9EB6A')
        'xgameruntime.dll'                = @(457728,  '7A60AD98CF323EA62D00026B7D96C9AC4424827B24BA0B4A23804877902AC289')
        'xmem.dll'                        = @(520192,  '20CD807933FF95126310C80EC360B4FB9DFD144FE3B5A9F3ECF8EE8624AF93F9')
    }

    if (-not ('BoxPcXsVisualModuleGateV1' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class BoxPcXsVisualModuleGateV1 {
    private const uint ATTR_DIR=16, ATTR_REPARSE=1024, FLAG_REPARSE=0x00200000, FLAG_BACKUP=0x02000000;
    [StructLayout(LayoutKind.Sequential)]
    private struct Info { public uint Attr,CreateLo,CreateHi,AccessLo,AccessHi,WriteLo,WriteHi,Volume,SizeHigh,SizeLow,Links,IndexHigh,IndexLow; }

    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    [DllImport("kernel32.dll", EntryPoint="CreateFileW",CharSet=CharSet.Unicode,ExactSpelling=true,SetLastError=true)]
    private static extern SafeFileHandle Open(string name,uint access,uint share,IntPtr security,uint disposition,uint flags,IntPtr template);
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    [DllImport("kernel32.dll", EntryPoint="CreateDirectoryW",CharSet=CharSet.Unicode,ExactSpelling=true,SetLastError=true)]
    [return:MarshalAs(UnmanagedType.Bool)]
    private static extern bool MakeDir(string name, IntPtr security);
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode,ExactSpelling=true,SetLastError=true)]
    [return:MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetFileInformationByHandle(SafeFileHandle file,out Info info);
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode,ExactSpelling=true,SetLastError=true)]
    private static extern uint GetFinalPathNameByHandleW(SafeFileHandle file,StringBuilder path,uint length,uint flags);
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    [DllImport("kernel32.dll", ExactSpelling=true,SetLastError=true)]
    private static extern uint GetFileType(SafeFileHandle file);

    private static string Absolute(string path) {
        if (path == null || path.Length < 3 || !((path[0]>='A' && path[0]<='Z') || (path[0]>='a' && path[0]<='z')) || path[1] != ':' || path[2] != '\\' ||
            !String.Equals(path,Path.GetFullPath(path),StringComparison.OrdinalIgnoreCase) ||
            path.IndexOf(':',2)>=0 || path.IndexOf('/')>=0) throw new IOException("noncanonical Windows path");
        return @"\\?\"+path;
    }
    public static SafeFileHandle OpenDirectory(string path) {
        SafeFileHandle f=Open(Absolute(path),0x80,3,IntPtr.Zero,3,FLAG_REPARSE|FLAG_BACKUP,IntPtr.Zero);
        if(f.IsInvalid) { int e=Marshal.GetLastWin32Error(); f.Dispose(); throw new Win32Exception(e,"open directory: "+path); }
        try { Check(f,path,true); return f; } catch { f.Dispose(); throw; }
    }
    public static void CreateDirectoryExclusive(string path) {
        if (!MakeDir(Absolute(path),IntPtr.Zero)) throw new Win32Exception(Marshal.GetLastWin32Error(),"exclusive stage directory");
    }
    public static FileStream OpenFile(string path,bool create) {
        // disposition 1 = CREATE_NEW. No DELETE or WRITE shares.
        SafeFileHandle f=Open(Absolute(path),create?0xc0000000u:0x80000000u,1,IntPtr.Zero,create?1u:3u,FLAG_REPARSE,IntPtr.Zero);
        if(f.IsInvalid) { int e=Marshal.GetLastWin32Error(); f.Dispose(); throw new Win32Exception(e,"open file: "+path); }
        try { Check(f,path,false); return new FileStream(f,create?FileAccess.ReadWrite:FileAccess.Read,65536,false); }
        catch { f.Dispose(); throw; }
    }
    public static void Check(SafeFileHandle f,string path,bool dir) {
        Info info;
        if(GetFileType(f)!=1) throw new IOException("not a disk handle: "+path);
        if(!GetFileInformationByHandle(f,out info)) throw new Win32Exception(Marshal.GetLastWin32Error(),"file information: "+path);
        if((info.Attr & ATTR_REPARSE)!=0 || ((info.Attr & ATTR_DIR)!=0)!=dir || (!dir && info.Links!=1))
            throw new IOException("unexpected reparse point, object type, or link count: "+path);
        StringBuilder actual=new StringBuilder(4096);
        uint count=GetFinalPathNameByHandleW(f,actual,(uint)actual.Capacity,0);
        if(count==0) throw new Win32Exception(Marshal.GetLastWin32Error(),"final path: "+path);
        if(count>=(uint)actual.Capacity || !String.Equals(actual.ToString(),Absolute(path),StringComparison.OrdinalIgnoreCase))
            throw new IOException("final path mismatch: "+path);
    }
    public static string FileId(SafeFileHandle f) {
        Info info;
        if(!GetFileInformationByHandle(f,out info)) throw new Win32Exception(Marshal.GetLastWin32Error(),"file identity");
        return String.Format("{0:X8}:{1:X8}{2:X8}",info.Volume,info.IndexHigh,info.IndexLow);
    }
    public static void CheckAmd64Pe(FileStream stream,bool expectDll) {
        long size=stream.Length;
        if(size<64) throw new IOException("too short for DLL");
        using (var br=new BinaryReader(stream,Encoding.UTF8,true)) {
            stream.Position=0;
            if(br.ReadUInt16()!=0x5a4d) throw new IOException("DLL DOS signature");
            stream.Position=0x3c; uint ofs=br.ReadUInt32();
            if(ofs<64 || ofs>size-26) throw new IOException("DLL header bound");
            stream.Position=ofs;
            if(br.ReadUInt32()!=0x00004550 || br.ReadUInt16()!=0x8664) throw new IOException("DLL PE/AMD64 signature");
            uint sections=br.ReadUInt16();
            stream.Position=ofs+20; uint optional=br.ReadUInt16(); uint characteristics=br.ReadUInt16();
            if(sections==0 || optional<112 || ofs+24L+optional+40L*sections>size ||
               (((characteristics&0x2000)!=0)!=expectDll) || (characteristics&0x0002)==0 || br.ReadUInt16()!=0x20b)
                throw new IOException("DLL PE32+ header/type/sections");
        }
        stream.Position=0;
    }
    public static async System.Threading.Tasks.Task<bool> SaveOutput(Stream input, Stream output) {
        int remaining=65536;
        var bytes=new byte[8192];
        bool truncated=false;
        for(int n;(n=await input.ReadAsync(bytes,0,bytes.Length).ConfigureAwait(false))!=0;) {
            int kept=Math.Min(n,remaining);
            if(kept!=0) await output.WriteAsync(bytes,0,kept).ConfigureAwait(false);
            remaining-=kept;
            truncated |= kept!=n;
        }
        return truncated;
    }
    public static string Sha256(FileStream stream) {
        stream.Position=0;
        try { using(var alg=System.Security.Cryptography.SHA256.Create()) {
            return BitConverter.ToString(alg.ComputeHash(stream)).Replace("-","");
        }} finally { stream.Position=0; }
    }
}
'@
    }
    $native = [BoxPcXsVisualModuleGateV1]
    $leases = [Collections.Generic.List[IDisposable]]::new()
    $directories = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $process = $null
    $session = $null
    function Lock-VisualDirectory([string]$dir) {
        if ($directories.Contains($dir)) { return }
        $parent = [IO.Directory]::GetParent($dir)
        if ($null -ne $parent) { Lock-VisualDirectory $parent.FullName }
        $leases.Add($native::OpenDirectory($dir))
        [void]$directories.Add($dir)
    }
    function Get-VisualNames([string]$dir) {
        @([IO.Directory]::EnumerateFileSystemEntries($dir) | ForEach-Object { [IO.Path]::GetFileName($_) } | Sort-Object)
    }
    function Open-VisualFile([string]$path, [bool]$create = $false) {
        Lock-VisualDirectory ([IO.Path]::GetDirectoryName($path))
        $f = $native::OpenFile($path, $create)
        $leases.Add($f)
        return ,$f
    }
    function Assert-VisualImage([IO.FileStream]$f, [int64]$length, [string]$sha, [bool]$dll) {
        if ($f.Length -ne $length -or $native::Sha256($f) -cne $sha) { throw "Reviewed image digest/length mismatch: $($f.Name)" }
        $native::CheckAmd64Pe($f, $dll)
    }
    try {
        # An arbitrary caller path never provides authority: the reviewed seal is checked first.
        $origin = [IO.Path]::GetDirectoryName($ModulePath)
        $seal = Open-VisualFile (Join-Path $origin $buildSealName)
        if ($seal.Length -gt 1048576 -or $native::Sha256($seal) -cne $buildSealSha) {
            throw 'The project-owned module build seal does not match the reviewed profile.'
        }
        $reader = [IO.StreamReader]::new($seal, [Text.Encoding]::UTF8, $true, 4096, $true)
        try { $lines = @($reader.ReadToEnd().TrimEnd() -split '\r?\n') } finally { $reader.Dispose() }
        if (@($lines | Where-Object { $_ -ceq "$moduleSha  $moduleName" }).Count -ne 1) {
            throw 'The reviewed seal does not name this exact owned module.'
        }
        $from = Open-VisualFile $ModulePath
        Assert-VisualImage $from $moduleBytes $moduleSha $true

        Lock-VisualDirectory $PrivateBin
        $expectedNames = @($images.Keys | Sort-Object) -join ','
        if (((Get-VisualNames $PrivateBin) -join ',') -cne $expectedNames) {
            throw 'The visual runtime directory is not the exact reviewed host and DLL bundle.'
        }
        foreach ($name in $images.Keys) {
            $file = Open-VisualFile (Join-Path $PrivateBin $name)
            Assert-VisualImage $file $images[$name][0] $images[$name][1] ($name.EndsWith('.dll', [StringComparison]::Ordinal))
        }
        $sessionName = 'BoxPCXS-Visual-Run-' + [DateTime]::UtcNow.ToString('yyyyMMdd-HHmmss', [Globalization.CultureInfo]::InvariantCulture) +
            '-' + [Guid]::NewGuid().ToString('N').Substring(0, 8)
        $session = Join-Path ([IO.Path]::GetDirectoryName($PrivateBin)) $sessionName
        $native::CreateDirectoryExclusive($session)
        Lock-VisualDirectory $session
        $paths = @{}
        foreach ($name in 'module', 'profile', 'localappdata', 'appdata', 'temp', 'config', 'saves', 'pls', 'pso', 'bcpack', 'logs') {
            $dir = Join-Path $session $name
            $native::CreateDirectoryExclusive($dir)
            Lock-VisualDirectory $dir
            $paths[$name] = $dir
        }
        $localModule = Join-Path $paths.module $moduleName
        $copy = Open-VisualFile $localModule $true
        $copyId = $null
        try {
            $from.CopyTo($copy)
            $copy.Flush($true)
            Assert-VisualImage $copy $moduleBytes $moduleSha $true
            $copyId = $native::FileId($copy.SafeFileHandle)
            if ($copyId -ceq $native::FileId($from.SafeFileHandle)) { throw 'The isolated module copy is not distinct.' }
        } finally { $copy.Dispose(); [void]$leases.Remove($copy) }
        $moduleLease = Open-VisualFile $localModule
        Assert-VisualImage $moduleLease $moduleBytes $moduleSha $true
        if ($native::FileId($moduleLease.SafeFileHandle) -cne $copyId) { throw 'The isolated module identity changed after copying.' }
        if (((Get-VisualNames $paths.module) -join ',') -cne $moduleName -or
            ((Get-VisualNames $PrivateBin) -join ',') -cne $expectedNames) { throw 'Unexpected loader-visible directory entry.' }

        $stdoutPath = Join-Path $paths.logs 'stdout.txt'
        $stderrPath = Join-Path $paths.logs 'stderr.txt'
        $stdout = Open-VisualFile $stdoutPath $true
        $stderr = Open-VisualFile $stderrPath $true
        $start = [Diagnostics.ProcessStartInfo]::new()
        $start.FileName = Join-Path $PrivateBin 'boxpcxs-host.exe'
        [void]$start.ArgumentList.Add('play-module')
        [void]$start.ArgumentList.Add($localModule)
        $start.WorkingDirectory = $session
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $start.RedirectStandardOutput = $true
        $start.RedirectStandardError = $true
        $start.Environment.Clear()
        $system = [Environment]::SystemDirectory
        $win = [IO.Path]::GetDirectoryName($system)
        $start.Environment['SystemRoot'] = $win
        $start.Environment['WINDIR'] = $win
        $start.Environment['PATH'] = $system
        $start.Environment['TEMP'] = $paths.temp
        $start.Environment['TMP'] = $paths.temp
        $start.Environment['USERPROFILE'] = $paths.profile
        $start.Environment['LOCALAPPDATA'] = $paths.localappdata
        $start.Environment['APPDATA'] = $paths.appdata
        $start.Environment['PC_COMPAT_GAMESAVE_DIR'] = $paths.saves
        $start.Environment['PC_COMPAT_PLS_DIR'] = $paths.pls
        $start.Environment['PC_COMPAT_D3D12_PSO_CACHE_DIR'] = $paths.pso
        $start.Environment['PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR'] = $paths.bcpack
        $start.Environment['PC_COMPAT_TELEMETRY_FILE'] = Join-Path $paths.logs 'telemetry.txt'
        $process = [Diagnostics.Process]::Start($start)
        if ($null -eq $process) { throw 'Windows did not create the reviewed host process.' }
        $outTask = $native::SaveOutput($process.StandardOutput.BaseStream, $stdout)
        $errTask = $native::SaveOutput($process.StandardError.BaseStream, $stderr)
        $timedOut = -not $process.WaitForExit(20000)
        if ($timedOut) {
            try { $process.Kill() } catch [InvalidOperationException] { if (!$process.HasExited) { throw } }
            if (!$process.WaitForExit(5000)) { throw 'The owned host did not retire after its timeout.' }
        }
        if (![Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@($outTask, $errTask), 5000)) {
            throw 'The owned host logs did not close.'
        }
        $stdout.Flush($true); $stderr.Flush($true)
        $outputTruncated = $outTask.GetAwaiter().GetResult() -or $errTask.GetAwaiter().GetResult()
        $stdout.Position = 0
        $logReader = [IO.StreamReader]::new($stdout, [Text.Encoding]::UTF8, $true, 4096, $true)
        try { $logLines = @($logReader.ReadToEnd() -split '\r?\n') } finally { $logReader.Dispose() }
        $hostSha = $images['boxpcxs-host.exe'][1]
        $runtimeSha = $images['d3d12_xs.dll'][1]
        $expectedMarker = '\A' + [regex]::Escape("$marker pid=$($process.Id) hosted_entry=1 argv=1 own_image=1 host_sha=$hostSha runtime=d3d12_xs.dll runtime_sha=$runtimeSha bytes=6849536") +
            ' file_id=[0-9A-F]{32} volume=[0-9A-F]{16} export=D3D12XboxCreateDevice export_owner=1 device_calls=0\z'
        $observed = @($logLines | Where-Object { $_ -cmatch $expectedMarker })
        $childExit = $process.ExitCode
        $passed = !$timedOut -and !$outputTruncated -and $childExit -eq 0 -and $observed.Count -eq 1
        $runnerExit = if ($timedOut) { 124 } elseif ($childExit -ne 0) { $childExit } elseif (!$passed) { 1 } else { 0 }
        $receipt = [ordered]@{
            mode = 'visual-startup-owned-module'
            profile = $profile
            launch_route = 'play-module'
            process_id = $process.Id
            child_exit = $childExit
            runner_exit = $runnerExit
            launched = $true
            timed_out = $timedOut
            output_truncated = $outputTruncated
            host_sha256 = $images['boxpcxs-host.exe'][1]
            module_sha256 = $moduleSha
            module_build_seal_sha256 = $buildSealSha
            d3d12_sha256 = $images['d3d12_xs.dll'][1]
            session = $session
            child_environment_keys = @($start.Environment.Keys | Sort-Object)
            private_config_dir = $paths.config
            private_saves_dir = $paths.saves
            private_pls_dir = $paths.pls
            private_pso_dir = $paths.pso
            private_bcpack_dir = $paths.bcpack
            private_temp_dir = $paths.temp
            stdout = $stdoutPath
            stderr = $stderrPath
            owned_module_passed = $passed
            game_launched = $false
        }
        $json = $receipt | ConvertTo-Json -Depth 3 -Compress
        $receiptFile = Open-VisualFile (Join-Path $paths.logs 'runner-receipt.json') $true
        $utf8 = [Text.Encoding]::UTF8.GetBytes($json + [Environment]::NewLine)
        $receiptFile.Write($utf8, 0, $utf8.Length)
        $receiptFile.Flush($true)
        return [pscustomobject]@{ ExitCode = $runnerExit; Json = $json }
    } catch {
        if ($session) { [Console]::Error.WriteLine("Owned visual session: $session") }
        throw
    } finally {
        if ($null -ne $process) {
            if (!$process.HasExited) {
                try { $process.Kill(); [void]$process.WaitForExit(5000) } catch { [Console]::Error.WriteLine('Unable to retire the owned host.') }
            }
            $process.Dispose()
        }
        for ($i = $leases.Count - 1; $i -ge 0; --$i) { $leases[$i].Dispose() }
    }
}
