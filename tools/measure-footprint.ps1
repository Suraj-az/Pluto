# Read-only inventory of an installation, or a completed paired process measurement.
[CmdletBinding(DefaultParameterSetName = 'Installation')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Installation')][string]$Installer,
    [Parameter(Mandatory, ParameterSetName = 'Installation')][string]$InstallDir,
    [Parameter(Mandatory, ParameterSetName = 'Preview')][string]$PreviewRun,
    [Parameter(ParameterSetName = 'Preview')][string]$Python = 'python.exe'
)
$ErrorActionPreference = 'Stop'
if ($PSCmdlet.ParameterSetName -eq 'Preview') {
    $folder = (Get-Item -LiteralPath $PreviewRun).FullName
    & $Python -B (Join-Path $PSScriptRoot 'measure-preview.py') --inspect $folder
    if ($LASTEXITCODE) { throw 'Preview traces are incomplete or inconsistent.' }
    return
}
if (!(Test-Path -LiteralPath (Join-Path $InstallDir 'Pluto.exe') -PathType Leaf)) {
    throw 'Choose a directory containing Pluto.exe.'
}
if (-not ('PlutoFootprint.Native' -as [type])) {
    Add-Type -Namespace PlutoFootprint -Name Native -MemberDefinition @"
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet=System.Runtime.InteropServices.CharSet.Unicode, SetLastError=true)]
public static extern uint GetCompressedFileSizeW(string path, out uint high);
[System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential)]
public struct StandardInfo {
    public long AllocationSize, EndOfFile;
    public uint NumberOfLinks;
    public byte DeletePending, Directory;
}
[System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError=true)]
public static extern bool GetFileInformationByHandleEx(Microsoft.Win32.SafeHandles.SafeFileHandle file,
    int infoClass, out StandardInfo info, uint size);
public static long Allocated(string path) {
    using (var f = System.IO.File.Open(path, System.IO.FileMode.Open, System.IO.FileAccess.Read,
                                       System.IO.FileShare.ReadWrite | System.IO.FileShare.Delete)) {
        StandardInfo info;
        if (!GetFileInformationByHandleEx(f.SafeFileHandle, 1, out info,
              (uint)System.Runtime.InteropServices.Marshal.SizeOf(typeof(StandardInfo))))
            throw new System.ComponentModel.Win32Exception(System.Runtime.InteropServices.Marshal.GetLastWin32Error());
        return info.AllocationSize;
    }
}
"@
}
function Measure-File([IO.FileInfo]$Item, [string]$Name) {
    [uint32]$high = 0
    $low = [PlutoFootprint.Native]::GetCompressedFileSizeW($Item.FullName, [ref]$high)
    if ($low -eq [uint32]::MaxValue -and [Runtime.InteropServices.Marshal]::GetLastWin32Error()) {
        throw "Allocation query failed for $Name"
    }
    [pscustomobject]@{
        Name = $Name
        Bytes = $Item.Length
        AllocatedBytes = [PlutoFootprint.Native]::Allocated($Item.FullName)
        CompressedBytes = ([uint64]$high -shl 32) + $low
        SHA256 = (Get-FileHash -LiteralPath $Item.FullName).Hash
    }
}
$root = (Get-Item -LiteralPath $InstallDir).FullName
$items = @(Get-ChildItem -File -LiteralPath $root | Where-Object Extension -in '.exe','.dll','.txt' )
$licenses = Join-Path $root 'licenses'
if (Test-Path -LiteralPath $licenses) { $items += @(Get-ChildItem -File -Recurse -LiteralPath $licenses) }
$files = @(foreach ($item in $items) { Measure-File $item ($item.FullName.Substring($root.TrimEnd([IO.Path]::DirectorySeparatorChar).Length + 1)) })
[pscustomobject]@{
    Version = (Get-Item -LiteralPath (Join-Path $root 'Pluto.exe')).VersionInfo.FileVersion
    Installer = Measure-File (Get-Item -LiteralPath $Installer) (Split-Path $Installer -Leaf)
    PayloadBytes = ($files | Measure-Object Bytes -Sum).Sum
    PayloadAllocatedBytes = ($files | Measure-Object AllocatedBytes -Sum).Sum
    PayloadCompressedBytes = ($files | Measure-Object CompressedBytes -Sum).Sum
    Files = $files
} | ConvertTo-Json -Depth 4
