`nitrogen` lists this folder as a Flutter asset for the WASM web build, which
nitro_http does not use: web runs on `fetch`. The folder ships so the asset
entry resolves.
