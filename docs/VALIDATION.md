<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Validation

The replacement qualification regime is based on production outcomes. It uses
actual application objects and native toolkits, not the previous smoke-test
sources or substitute GTK headers.

## Commands

- `make check`: documentation, source governance, strict native compilation,
  installer integrity fixtures, static analysis, portability and production
  contracts including actual GTK page navigation under Xvfb.
- `make qualification-check`: non-GUI Linux contracts with independent
  oracles, disposable child processes and isolated fixture storage.
- `make qualification-gui`: nine-page navigation, resize and shutdown.
- `make qualification-workers`: blocked storage and repeated worker lifecycle.
- `make sanitizer-check`: rebuild the product with ASan and UBSan and
  execute the new native and graphical contracts.
- `make coverage-check`: instrument the actual production translation units.
  Coverage data is diagnostic, not a declaration of feature completeness.
- `make qualification-complete`: fail while any required domain remains open.
  This is a mandatory release-bundle dependency.

The Windows recipe runs the new Win32 qualification program and launches the
exact executable. Release jobs qualify the exact Debian package and
checksum-bearing native installer, including disconnected installation,
native build, reinstall, launch, purge and shared font ownership. The immutable
publication workflow consumes only sealed qualified assets and never rebuilds.

## Evidence and scope

See [the coverage register](QUALIFICATION.md). A passing implemented contract
does not turn an untested feature into a pass. The machine-readable
`support/qualification-scope.txt` tracks outstanding qualification domains;
OPEN blocks sealing a new release. Closing one requires implemented and
successfully executed independent coverage. Published releases are not modified.
Physical hardware qualification must identify the actual device, driver and
platform; simulated evidence is not interchangeable.

Ordinary checks do not retrieve external dependencies. Real release generation
downloads pinned source archives and any missing verified font seed inputs.
Fixture installer checks create an isolated local Git repository and never
install a package or contact a network.
