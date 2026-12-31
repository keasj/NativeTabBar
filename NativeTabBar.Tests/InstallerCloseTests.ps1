[CmdletBinding()]
param([string]$Executable)
$ErrorActionPreference = 'Stop'
$directory = Join-Path $PSScriptRoot ('..\artifacts\installer-close-tests\with space ' + [guid]::NewGuid().ToString('N'))
$directory = (New-Item -ItemType Directory -Path $directory -Force).FullName
if (!$Executable) {
    # Windows PowerShell must preserve both MSBuild directory arguments under a spaced root.
    foreach ($file in 'tools\Build-InstallerClose.ps1','NativeTabBar.Setup\InstallerClose.vcxproj','NativeTabBar.Setup\InstallerClose.cpp') {
        $destination = Join-Path $directory $file
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination)) | Out-Null
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot "..\$file") -Destination $destination
    }
    $Executable = & (Join-Path $directory 'tools\Build-InstallerClose.ps1')
}
$helper = Join-Path $directory 'Close.exe'
Copy-Item -LiteralPath $Executable -Destination $helper
$target = Join-Path $directory 'NativeTabBar.exe'
$sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value

# A private window with the production class name. The fixture acknowledges
# WM_CLOSE but stays alive until its simulated file operation completes.
$fixture = @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
class Fixture {
    delegate IntPtr Proc(IntPtr w, uint m, IntPtr a, IntPtr b);
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
    struct WindowClass {
        public uint style;
        public Proc proc;
        public int classExtra, windowExtra;
        public IntPtr instance, icon, cursor, brush;
        public string menu, name;
    }
    [DllImport("user32", CharSet=CharSet.Unicode)] static extern ushort RegisterClass(ref WindowClass wc);
    [DllImport("user32", CharSet=CharSet.Unicode)] static extern IntPtr CreateWindowEx(int ex, string c, string title, int style, int x, int y, int width, int height, IntPtr parent, IntPtr menu, IntPtr instance, IntPtr param);
    [DllImport("user32", CharSet=CharSet.Unicode)] static extern IntPtr DefWindowProc(IntPtr w, uint m, IntPtr a, IntPtr b);
    [DllImport("user32", CharSet=CharSet.Unicode)] static extern bool PeekMessage(IntPtr msg, IntPtr h, uint lo, uint hi, uint remove);
    [DllImport("user32", CharSet=CharSet.Unicode)] static extern IntPtr DispatchMessage(IntPtr msg);
    static bool requested;
    static IntPtr Receive(IntPtr w, uint m, IntPtr a, IntPtr b) {
        if (m != 16) return DefWindowProc(w,m,a,b);
        requested = true;
        File.WriteAllText("requested","close");
        return IntPtr.Zero;
    }
    static int Main(string[] args) {
        var wc = new WindowClass { name="NativeTabBar.NativeShell", proc=Receive, instance=Marshal.GetHINSTANCE(typeof(Fixture).Module) };
        if (RegisterClass(ref wc)==0 || CreateWindowEx(0,wc.name,"fixture",0,0,0,0,0,args[0]=="message"?new IntPtr(-3):IntPtr.Zero,IntPtr.Zero,wc.instance,IntPtr.Zero)==IntPtr.Zero) return 2;
        IntPtr msg=Marshal.AllocHGlobal(128);
        File.WriteAllText("ready","ready");
        var clock=System.Diagnostics.Stopwatch.StartNew();
        while (!File.Exists("finish") && clock.ElapsedMilliseconds<45000) {
            while (PeekMessage(msg,IntPtr.Zero,0,0,1)) DispatchMessage(msg);
            if (requested && args[0]!="busy") { Thread.Sleep(350); break; }
            Thread.Sleep(10);
        }
        GC.KeepAlive(wc.proc);
        return 0;
    }
}
'@
Add-Type -TypeDefinition $fixture -OutputAssembly $target -OutputType WindowsApplication

function Invoke-Close([string]$Path, [string]$Owner, [bool]$Success) {
    $p = Start-Process $helper -ArgumentList ('"' + $Path + '" "' + $Owner + '"') -WindowStyle Hidden -PassThru
    if (!$p.WaitForExit(20000) -or ($p.ExitCode -eq 0) -ne $Success) { throw "Unexpected close result: $($p.ExitCode)" }
}
Invoke-Close $target $sid $true
Invoke-Close $target 'invalid' $false
foreach ($mode in 'normal','message','busy') {
    $work = (New-Item -ItemType Directory -Path (Join-Path $directory $mode)).FullName
    $p = Start-Process $target -WorkingDirectory $work -ArgumentList $mode -WindowStyle Hidden -PassThru
    try {
        for ($i=0; $i -lt 100 -and !(Test-Path "$work\ready") -and !$p.HasExited; ++$i) { Start-Sleep -Milliseconds 50 }
        if (!(Test-Path "$work\ready")) { throw 'Fixture did not start.' }
        Invoke-Close "$work\NativeTabBar.exe" $sid $true
        Invoke-Close $target 'S-1-0-0' $true
        if ($p.HasExited -or (Test-Path "$work\requested")) { throw 'Wrong path or SID received a close request.' }
        $watch = [Diagnostics.Stopwatch]::StartNew()
        Invoke-Close $target $sid ($mode -ne 'busy')
        if (!(Test-Path "$work\requested")) { throw 'Missing WM_CLOSE.' }
        if ($mode -eq 'busy') {
            if ($p.HasExited -or $watch.ElapsedMilliseconds -lt 9900) { throw 'Pending operation interrupted or timeout shortened.' }
        } elseif (!$p.HasExited) { throw 'Helper did not wait for exit.' }
        Write-Output "PASS installer close $mode"
    } finally {
        [IO.File]::WriteAllBytes("$work\finish", [byte[]]@())
        if (!$p.WaitForExit(5000)) { throw 'Fixture did not finish.' }
    }
}
