#requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Project,
    [string]$Cooker=(Join-Path $PSScriptRoot '../build/windows-release/bin/nane_content_cooker.exe'),
    [ValidateSet('Prepare','Retire','Restore')][string]$Action='Prepare',
    [guid]$Migration
)
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$root=(Get-Item -LiteralPath $Project).FullName
$assets=Join-Path $root 'assets'
$store=Join-Path $assets 'store.nane'
$catalog=Join-Path $store 'catalog.naneidx'
$base=Join-Path $root '.nane/migrations'
function Assert-PlainPath([string]$File) {
    $at=[IO.Path]::GetFullPath($File)
    if ($at -ne $root -and !$at.StartsWith("$root\",[StringComparison]::OrdinalIgnoreCase)) { throw "Outside project $at" }
    while ($at) {
        if (Test-Path -LiteralPath $at) {
            $item=Get-Item -LiteralPath $at -Force
            if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked path $at" }
        }
        if ($at -eq $root) { return }
        $at=Split-Path -Parent $at
    }
    throw 'Invalid project path'
}
function Get-SourcePath([string]$Name) {
    if (!$Name -or $Name -match '(^|/)(\.{1,2}|[.](nane|git)|store[.]nane)(/|$)|[\\:]|^/' -or
        $Name -cnotmatch '[.](json|nanecanvas|nanemesh|nanetex|naneskin|nanemorph|naneanim|wav|png|jpg|jpeg|pgm|bin)$') {
        throw "Unsupported recovery record $Name"
    }
    $path=[IO.Path]::GetFullPath((Join-Path $assets $Name))
    if (!$path.StartsWith("$assets\",[StringComparison]::OrdinalIgnoreCase)) { throw "Outside assets $path" }
    return $path
}
function Get-SourceFiles([string]$Directory) {
    foreach($f in Get-ChildItem -LiteralPath $Directory -Force) {
        if ($f.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked source $($f.FullName)" }
        if ($f.PSIsContainer) {
            if ($f.FullName -ne $store -and $f.Name -notin @('.git','.nane','sources','saved','work','cache','build','logs')) {
                Get-SourceFiles $f.FullName
            }
        } elseif ($f.Name -cmatch '[.](json|nanecanvas|nanemesh|nanetex|naneskin|nanemorph|naneanim|wav|png|jpg|jpeg|pgm|bin)$') {
            $name=[IO.Path]::GetRelativePath($assets,$f.FullName).Replace('\','/')
            if ($name.StartsWith('saves/') -or $name.EndsWith('.nanesave.json')) {
                $saved=Join-Path "$root/saved/profiles/default/saves" $f.Name
                Assert-PlainPath $saved
                if (!(Test-Path -LiteralPath $saved) -or (Get-FileHash -LiteralPath $saved).Hash -ne (Get-FileHash -LiteralPath $f.FullName).Hash) {
                    throw "Unmigrated or changed player save $name"
                }
            }
            $name
        }
    }
}
function Invoke-Conversion([string]$Mode) {
    & $Cooker --migrate-storage $root $Mode
    if ($LASTEXITCODE) { throw "Storage migration failed $Mode" }
}
function Assert-ClosedProject {
    $executable=[IO.Path]::GetFileName($root).Replace("'","") + '.exe'
    $busy=Get-CimInstance Win32_Process -Filter "Name='nane_editor.exe' OR Name='nane.exe' OR Name='nane_board.exe' OR Name='$executable'" |
        Where-Object { $_.CommandLine -like "*$root*" -or $_.ExecutablePath -like "$root\*" }
    if ($busy) { throw "Close this project first (PID $($busy.ProcessId -join ', '))" }
}
Assert-PlainPath $base
Assert-PlainPath $assets
Assert-ClosedProject
$manifest=Get-Content -LiteralPath "$root/project.naneproject.json" -Raw|ConvertFrom-Json
if ($manifest.version -ne 2 -or $manifest.storage.mode -ne 'dev') { throw 'Run --migrate-storage <project> --apply first' }
if ($Action -eq 'Prepare') {
    if (Test-Path -LiteralPath $store) { throw 'Already binary. Use Retire with the original migration ID.' }
    $Migration=[guid]::NewGuid()
} elseif (!$Migration -or $Migration -eq [guid]::Empty) { throw 'Specify the backup ID using -Migration' }
$backup=Join-Path $base $Migration.ToString()
$archive=Join-Path $backup 'sources.zip'
$receipt=Join-Path $backup 'verified.sha256'
Assert-PlainPath $archive
Assert-PlainPath $receipt
if ($Action -eq 'Prepare') {
    $names=@(Get-SourceFiles $assets)
    if (!$names.Count) { throw 'Nothing to migrate' }
    New-Item -ItemType Directory -Path $backup |Out-Null
    Write-Host "Recovery ID $Migration. Archiving $($names.Count) inputs"
    $zip=[IO.Compression.ZipFile]::Open($archive,'Create')
    try {
        foreach ($name in $names) {
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip,(Get-SourcePath $name),$name,'NoCompression')
        }
    } finally { $zip.Dispose() }
    Invoke-Conversion '--binary'
    Assert-PlainPath $catalog
    $stamp=@((Get-FileHash -LiteralPath $catalog).Hash,(Get-FileHash -LiteralPath $archive).Hash)
    [IO.File]::WriteAllLines($receipt,[string[]]$stamp)
}
Assert-PlainPath $catalog
$stamp=[IO.File]::ReadAllLines($receipt)
if ($stamp.Length -ne 2 -or (Get-FileHash -LiteralPath $archive).Hash -ne $stamp[1] -or
    (Get-FileHash -LiteralPath $catalog).Hash -ne $stamp[0]) { throw 'Archive or catalog changed. Manual review required.' }
$zip=[IO.Compression.ZipFile]::OpenRead($archive)
try {
    $files=[Collections.Generic.Dictionary[string,string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $zip.Entries) {
        $path=Get-SourcePath $entry.FullName
        $stream=$entry.Open()
        try { $hash=[Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream)) }
        finally { $stream.Dispose() }
        $files.Add($path,$hash)
    }
    $present=@(Get-SourceFiles $assets)
    foreach ($name in $present) {
        $path=Get-SourcePath $name
        if (!$files.ContainsKey($path) -or (Get-FileHash -LiteralPath $path).Hash -ne $files[$path]) {
            throw "New or changed input $name"
        }
    }
    if ($Action -eq 'Prepare' -and $files.Count -ne $present.Count) { throw 'Inventory changed' }
    if ($Action -eq 'Restore') {
        foreach ($entry in $zip.Entries) {
            $path=Get-SourcePath $entry.FullName
            Assert-PlainPath $path
            if (!(Test-Path -LiteralPath $path)) {
                [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path))
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry,$path,$false)
            }
            if ((Get-FileHash -LiteralPath $path).Hash -ne $files[$path]) { throw "Restore failed for $path" }
        }
        Assert-ClosedProject
        Assert-PlainPath $store
        if ((Get-FileHash -LiteralPath $catalog).Hash -ne $stamp[0]) { throw 'Catalog changed' }
        $retained=Join-Path $backup 'store.nane'
        if (Test-Path -LiteralPath $retained) { throw "Already exists $retained" }
        Move-Item -LiteralPath $store -Destination $retained
    } elseif ($Action -eq 'Retire') {
        # Originals are still present by design. The receipt and inventory above
        # protect them independently of the binary catalog and segment check.
        Invoke-Conversion '--verify-catalog'
        Assert-ClosedProject
        if ((Get-FileHash -LiteralPath $catalog).Hash -ne $stamp[0]) { throw 'Catalog changed' }
        foreach ($name in $present) {
            $path=Get-SourcePath $name
            if ((Get-FileHash -LiteralPath $path).Hash -ne $files[$path]) { throw "Changed during migration $path" }
            Remove-Item -LiteralPath $path -ErrorAction Stop
        }
        if (@(Get-SourceFiles $assets).Count) { throw 'Unexpected loose files after retirement' }
        $parents=[Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach($path in $files.Keys) {
            $dir=[IO.Path]::GetDirectoryName($path)
            while ($dir -and $dir -ne $assets -and $parents.Add($dir)) {
                $dir=[IO.Path]::GetDirectoryName($dir)
            }
        }
        # Remove only empty ancestors of verified inputs, deepest first.
        foreach($dir in $parents | Sort-Object Length -Descending) {
            if (!(Test-Path -LiteralPath $dir -PathType Container)) { continue }
            Assert-PlainPath $dir
            if (!(Get-ChildItem -LiteralPath $dir -Force | Select-Object -First 1)) {
                [IO.Directory]::Delete($dir,$false)
            }
        }
    }
    Write-Host "$Action complete, $($files.Count) verified inputs, recovery ID $Migration"
} finally { $zip.Dispose() }
