// The vendored secp256k1 looks for the browser's "self.crypto". Imported first, so it is set before that module loads.
globalThis.self ??= globalThis;
