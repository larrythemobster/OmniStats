Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Write-LabDownload {
    param(
        [IO.Stream]$Stream,
        [string]$Path,
        [string]$File,
        [ValidateSet('', 'upgrade', 'unavailable', 'truncated', 'interrupt', 'corrupt')][string]$Fault
    )
    $reader = [IO.StreamReader]::new($Stream, [Text.Encoding]::ASCII, $false, 1024, $true)
    try {
        $line = $reader.ReadLine()
        if (!$line -or !$line.StartsWith('GET ') -or $line.Split(' ')[1].Split('?')[0] -cne "/$Path") {
            throw "Expected $Path. Got $line."
        }
        while ($reader.ReadLine()) {}
    } finally { $reader.Dispose() }
    $length = (Get-Item -LiteralPath $File).Length
    $status = '200 OK'
    if ($Fault -eq 'unavailable') { $status = '503 Service Unavailable'; $length = 0 }
    $header = [Text.Encoding]::ASCII.GetBytes("HTTP/1.1 $status`r`nContent-Length: $length`r`nConnection: close`r`n`r`n")
    $Stream.Write($header, 0, $header.Length)
    if (!$length) { return }
    $body = [IO.File]::OpenRead($File)
    try {
        if ($Fault -eq 'corrupt') { $Stream.WriteByte($body.ReadByte() -bxor 1) }
        if ($Fault -in 'interrupt', 'truncated') {
            $chunk = [byte[]]::new(65536)
            $Stream.Write($chunk, 0, $body.Read($chunk, 0, $chunk.Length))
        } else { $body.CopyTo($Stream) }
    } finally { $body.Dispose() }
}

Export-ModuleMember -Function Write-LabDownload
