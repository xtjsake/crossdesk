## RustDesk macOS ARM64

The Actions package is an intermediate build. Use the NAS release tool to
verify its digest and sign the application on the release Mac before updating
the live channel. Installing an intermediate build can invalidate privacy grants.

Keep the application at /Applications/RustDesk.app with bundle ID cn.crossdesk.app.
macos-cert.sha256 pins the DER SHA-256 of the dedicated application certificate.
Preserve the same certificate and private key across upgrades. Replacing the
certificate changes the app's macOS identity and may require renewed consent.
This certificate is self-signed and does not provide Apple notarization.
The independent Ed25519 key in update.pub verifies update metadata.
