// 输入为 GitHub /releases/latest 的 JSON。版本徽章和两个下载地址必须来自同一次发布。
import { readFileSync, writeFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';

export function updateReleaseLinks(readme, release, repository) {
    if (release.draft !== false || release.prerelease !== false || !release.published_at) {
        throw new Error('Expected a published stable release.');
    }
    const tag = release.tag_name;
    const version = /^v?(\d+\.\d+\.\d+)$/.exec(tag)?.[1];
    if (!version || !repository || release.html_url !== `https://github.com/${repository}/releases/tag/${tag}`) {
        throw new Error('Unexpected release tag or repository.');
    }

    function download(suffix) {
        const name = `UltraDesktop-${version}-Windows-x64-${suffix}`;
        const matches = release.assets.filter(asset => asset.name === name);
        const asset = matches[0];
        const url = `https://github.com/${repository}/releases/download/${tag}/${name}`;
        if (matches.length !== 1 || asset.state !== 'uploaded' || !(asset.size > 0) ||
            asset.browser_download_url !== url) {
            throw new Error(`Missing, incomplete or unexpected release asset: ${name}`);
        }
        return url;
    }

    const start = '<!-- release-links:start -->';
    const end = '<!-- release-links:end -->';
    const left = readme.indexOf(start);
    const right = readme.indexOf(end);
    if (left < 0 || right <= left || left !== readme.lastIndexOf(start) || right !== readme.lastIndexOf(end)) {
        throw new Error('Expected exactly one release-links block in README.md.');
    }
    const links = [
        start,
        `[release-badge]: https://img.shields.io/badge/Latest-${tag}-0969DA?logo=github&logoColor=white`,
        `[windows-setup]: ${download('Setup.exe')}`,
        `[windows-portable]: ${download('Portable.zip')}`,
        end,
    ].join(readme.includes('\r\n') ? '\r\n' : '\n');
    return readme.slice(0, left) + links + readme.slice(right + end.length);
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    const release = JSON.parse(readFileSync(0, 'utf8'));
    const readme = readFileSync('README.md', 'utf8');
    const updated = updateReleaseLinks(readme, release, process.env.GITHUB_REPOSITORY);
    if (updated !== readme) {
        writeFileSync('README.md', updated, 'utf8');
        console.log(`Updated README.md for ${release.tag_name}.`);
    } else {
        console.log(`README.md already matches ${release.tag_name}.`);
    }
}
