# ScreenRecorder website

The public ScreenRecorder website is a static Astro site isolated from the native Windows and Fedora applications.

## Local development

Requires Node.js 20.3+ and pnpm.

```sh
pnpm install
pnpm dev
pnpm build
```

## Website structure

The static site is organized around the product homepage, platform-aware downloads, an evidence-led performance page, documentation, changelog, about, privacy, and 404 routes. Documentation search indexes the published docs pages in the browser and does not send queries to a service. Product visuals are lightweight CSS/SVG illustrations; the hero is ready for a real application screenshot when one is supplied.

## Release metadata

`src/data/releases.json` is the checked-in fallback. `pnpm prebuild` and `pnpm predev` run `scripts/sync-releases.mjs`, which queries the public GitHub Releases API and refreshes version, date, asset size, SHA-256 digest, download link, and recent release notes. If the API is unavailable, the script keeps the checked-in metadata and reports a warning. It fails only if there is no usable fallback.

Run `pnpm sync:releases` explicitly to refresh metadata. The canonical URL is centralized in `astro.config.mjs`.

## Local checks

```sh
pnpm build
```

This runs the Astro type/content checks and generates all static routes in `dist/`.

## Deployment

The project has a `deploy:pages` script for an intentional manual Cloudflare Pages release. Do not run it as part of ordinary local development or website review. GitHub Actions workflows are managed separately and are not required for local builds.
