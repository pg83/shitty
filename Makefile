.PHONY: pkg release
pkg: release
	@set -eu; \
	stage=$$(mktemp -d "$$PWD/.build-darwin/installer.XXXXXX"); \
	root="$$stage/root"; app="$$root/Pretty.app"; \
	version=$$(.build-darwin/pt -version | awk 'NR==1 {print $$2}'); \
	test -n "$$version"; \
	out="$$PWD/Pretty-$$version-arm64.pkg"; \
	otool -L .build-darwin/pt | awk 'NR>1 && $$1 !~ /^\/(System|usr\/lib)\// {print; exit 1}'; \
	mkdir "$$root"; \
	sh dev/package_macos_app.sh Pretty com.pg83.pretty pt bin/pt/pretty.svg .build-darwin/pt "$$app"; \
	for key in CFBundleVersion CFBundleShortVersionString; do \
	  plutil -replace "$$key" -string "$$version" "$$app/Contents/Info.plist"; \
	done; \
	codesign --force --sign - "$$app"; \
	pkgbuild --analyze --root "$$root" "$$stage/components.plist"; \
	plutil -replace 0.BundleIsRelocatable -bool false "$$stage/components.plist"; \
	pkgbuild --root "$$root" --component-plist "$$stage/components.plist" --install-location /Applications --identifier com.pg83.pretty.pkg --version "$$version" "$$out"; \
	pkgutil --expand-full "$$out" "$$stage/check"; \
	installed="$$stage/check/Payload/Pretty.app"; \
	codesign --verify --deep --strict "$$installed"; \
	cmp "$$app/Contents/MacOS/pt" "$$installed/Contents/MacOS/pt"; \
	"$$installed/Contents/MacOS/pt" -version; \
	shasum -a 256 "$$out"
release:
	sh dev/build_brew_macos.sh

.PHONY: dmg
dmg: release
	@set -eu; \
	for name in Pretty Shitty; do \
	  case "$$name" in Pretty) exe=pt; id=pretty ;; Shitty) exe=st; id=shitty ;; esac; \
	  stage=$$(mktemp -d "$$PWD/.build-darwin/dmg.XXXXXX"); \
	  app="$$stage/$$name.app"; \
	  sh dev/package_macos_app.sh "$$name" "com.pg83.$$id" "$$exe" "bin/$$exe/$$id.svg" ".build-darwin/$$exe" "$$app"; \
	  codesign --force --sign - "$$app"; \
	  codesign --verify --deep --strict "$$app"; \
	  ln -s /Applications "$$stage/Applications"; \
	  out="$$PWD/$$name-arm64.dmg"; \
	  hdiutil create -ov -format UDZO -volname "$$name" -srcfolder "$$stage" "$$out"; \
	  hdiutil verify "$$out"; \
	done

# Match the dependency order in CONTRIBUTING.md. Use make -k -j3
# check-linux-ci to keep independent checks running after a failure.
.PHONY: check-linux-ci ci-build ci-tests ci-build-asan ci-tests-asan ci-build-ubsan ci-tests-ubsan
check-linux-ci: ci-tests ci-tests-asan ci-tests-ubsan
ci-tests ci-build-asan ci-build-ubsan: ci-build
ci-tests-asan: ci-build-asan
ci-tests-ubsan: ci-build-ubsan
ci-build ci-tests ci-build-asan ci-tests-asan ci-build-ubsan ci-tests-ubsan:
	nix build -L --no-link .#checks.x86_64-linux.$(@:ci-%=%)
