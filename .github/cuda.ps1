# Use the Windows compiler and runtime from NVIDIA's CUDA 12.9.0 manifest.
# https://developer.download.nvidia.com/compute/cuda/redist/redistrib_12.9.0.json
$ErrorActionPreference = 'Stop'
# Extract the runtime last so its LICENSE goes into the CUDA download.
$packages = [ordered]@{
    'cuda_nvcc' = @('12.9.41', 'b83e3d6e57a078ba064051782d6312fbe4a3c8f73d6fe771b768e924a5d95788')
    'cuda_cccl' = @('12.9.27', '17aaa7c6b8f94a417d8f3261780b7e34b9cbdfab7513bce86768623b06aa28b5')
    'cuda_cudart' = @('12.9.37', 'f96afe6df898bc8510c48b44668bd9f825731efbf460f3640a922b2b8ae59ccc')
}
$root = Join-Path $env:RUNNER_TEMP 'cuda-12.9'
New-Item -ItemType Directory -Path $root | Out-Null
foreach ($name in $packages.Keys) {
    $version, $sha = $packages[$name]
    $file = "$name-windows-x86_64-$version-archive.zip"
    $zip = Join-Path $env:RUNNER_TEMP $file
    $url = "https://developer.download.nvidia.com/compute/cuda/redist/$name/windows-x86_64/$file"
    curl.exe --fail --silent --show-error --location --retry 2 --max-time 180 --output $zip $url
    if ($LASTEXITCODE -ne 0 -or (Get-FileHash -LiteralPath $zip).Hash -ne $sha) {
        throw "Could not verify $file."
    }
    tar.exe -xf $zip -C $root --strip-components 1
    if ($LASTEXITCODE -ne 0) { throw "Could not extract $file." }
}
"CUDA_PATH=$root" >> $env:GITHUB_ENV
