# Static check: vb6_bag_make_picture icon-first path (blade 371)
# Locks ComCtlsDemo StatusBar panel transparency matching ListView1 icon rendering

$ErrorActionPreference = "Stop"
$root = Join-Path $PSScriptRoot ".."
$src  = Join-Path $root "src\rtl\core\vb6forms\uc\uc_propbag.c"
if (-not (Test-Path $src)) { Write-Host "FAIL P0: uc_propbag.c not found"; exit 1 }
$text = [IO.File]::ReadAllText($src)
$fails = @()

if ($text -notmatch 'CreateIconIndirect\s*\(') {
    $fails += "P1: no CreateIconIndirect call in uc_propbag.c (icon path removed?)"
}
if ($text -notmatch 'pd\.picType\s*=\s*PICTYPE_ICON') {
    $fails += "P2: PICTYPE_ICON branch missing (fallback would still bake silver)"
}
if ($text -notmatch 'biBitCount\s*=\s*1\s*;') {
    $fails += "P3: 1bpp mask DIB not created (needed for ICON AND mask)"
}
if ($text -notmatch 'DestroyIcon\s*\(\s*hIcon\s*\)') {
    $fails += "P4: DestroyIcon(hIcon) cleanup missing (would leak on OleCreatePictureIndirect fail)"
}
if ($text -notmatch 'if\s*\(\s*hasMask\s*&&\s*halfHeight') {
    $fails += "P5: icon branch not gated on hasMask && halfHeight"
}
if ($text -notmatch 'pd\.icon\.hicon\s*=\s*hIcon') {
    $fails += "P6: pd.icon.hicon assignment missing (SDK PICTDESC union member)"
}

if ($fails.Count -eq 0) {
    Write-Host "PASS: vb6_bag_make_picture icon path (P1..P6)"
    exit 0
}
Write-Host "FAIL: vb6_bag_make_picture icon path"
$fails | ForEach-Object { Write-Host "  $_" }
exit 1
