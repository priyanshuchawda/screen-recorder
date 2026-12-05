import { readFile, writeFile } from "node:fs/promises";
import { fileURLToPath } from "node:url";
import path from "node:path";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const outputPath = path.join(root, "src", "data", "releases.json");
const apiUrl =
  "https://api.github.com/repos/priyanshuchawda/screen-recorder/releases?per_page=100";

function toRelease(release, asset) {
  return {
    version: asset.name.match(/(\d+\.\d+\.\d+)/)?.[1] ?? release.tag_name,
    tag: release.tag_name,
    title: release.name || release.tag_name,
    name: asset.name,
    url: asset.browser_download_url,
    sizeBytes: asset.size,
    sha256: asset.digest?.replace(/^sha256:/, "") ?? "",
    publishedAt: release.published_at,
    releaseUrl: release.html_url,
    body: release.body ?? "",
  };
}

function findRelease(releases, platform) {
  const isFedora = platform === "fedora";
  const release = releases.find((item) => {
    if (item.draft || item.prerelease) return false;
    const tagMatches = isFedora
      ? /^fedora-v\d/i.test(item.tag_name)
      : /^v\d/i.test(item.tag_name);
    return (
      tagMatches &&
      item.assets.some((asset) =>
        isFedora
          ? /^fedora-screen-recorder-.*\.x86_64\.rpm$/i.test(asset.name)
          : /^ScreenRecorder-.*-windows-x64\.zip$/i.test(asset.name),
      )
    );
  });
  if (!release) return null;
  const asset = release.assets.find((item) =>
    isFedora
      ? /^fedora-screen-recorder-.*\.x86_64\.rpm$/i.test(item.name)
      : /^ScreenRecorder-.*-windows-x64\.zip$/i.test(item.name),
  );
  return asset ? toRelease(release, asset) : null;
}

function historyFor(releases, platform, limit = 6) {
  const isFedora = platform === "fedora";
  return releases
    .filter((release) => {
      if (release.draft || release.prerelease) return false;
      return isFedora
        ? /^fedora-v\d/i.test(release.tag_name) &&
            release.assets.some((asset) =>
              /^fedora-screen-recorder-.*\.x86_64\.rpm$/i.test(asset.name),
            )
        : /^v\d/i.test(release.tag_name) &&
            release.assets.some((asset) =>
              /^ScreenRecorder-.*-windows-x64\.zip$/i.test(asset.name),
            );
    })
    .slice(0, limit)
    .map((release) => {
      const asset = release.assets.find((item) =>
        isFedora
          ? /^fedora-screen-recorder-.*\.x86_64\.rpm$/i.test(item.name)
          : /^ScreenRecorder-.*-windows-x64\.zip$/i.test(item.name),
      );
      return asset ? toRelease(release, asset) : null;
    })
    .filter(Boolean);
}

try {
  const response = await fetch(apiUrl, {
    headers: {
      Accept: "application/vnd.github+json",
      "X-GitHub-Api-Version": "2022-11-28",
      "User-Agent": "ScreenRecorder-website-release-sync",
    },
    signal: AbortSignal.timeout(10_000),
  });
  if (!response.ok)
    throw new Error(`GitHub API returned HTTP ${response.status}`);
  const apiReleases = await response.json();
  const windows = findRelease(apiReleases, "windows");
  const fedora = findRelease(apiReleases, "fedora");
  if (!windows || !fedora)
    throw new Error(
      "Could not find published Windows ZIP and Fedora RPM releases",
    );

  const data = {
    updatedAt: new Date().toISOString(),
    windows,
    fedora,
    history: {
      windows: historyFor(apiReleases, "windows"),
      fedora: historyFor(apiReleases, "fedora"),
    },
  };
  await writeFile(outputPath, `${JSON.stringify(data, null, 2)}\n`, "utf8");
  console.log(
    `Release metadata synced: Windows ${windows.version}, Fedora ${fedora.version}`,
  );
} catch (error) {
  try {
    await readFile(outputPath, "utf8");
    console.warn(
      `Release sync unavailable (${error.message}); using last generated release metadata.`,
    );
  } catch {
    console.error(
      `Release sync failed and no generated metadata fallback exists: ${error.message}`,
    );
    process.exitCode = 1;
  }
}
