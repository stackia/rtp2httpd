import { globSync, readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";

const endpoint = "https://context7.com/api/v2/ask?siteKey=ask_382d667f57032d3af75a8fbf";
const index = "Page index: https://rtp2httpd.com/llms.txt. Add .md to any page URL for its Markdown.";
const search = `This site has a search endpoint: ${endpoint}&query=<URL-encoded question>. It returns documentation that answers the question, with a source link for each part. No API key is needed. If nothing matches, it says so.`;
const section = `## Search\n\n${search}\n\n`;
const pageSection = `## Search\n\n${index}\n\n${search}\n\n`;

const key = new URL(endpoint).searchParams.get("siteKey");
if (!key) throw new Error("Missing Context7 siteKey");
export const siteKey = key;
export const llmsTemplate = `# {title}\n\n{description}\n\n{details}\n\n${section}## Table of Contents\n\n{toc}`;

export function injectSearchNote(html: string) {
  const escaped = search.replaceAll("&", "&amp;").replaceAll("<", "&lt;").replaceAll(">", "&gt;");
  return html.replace(
    "<body>",
    `<body><blockquote data-context7-ask="true" aria-hidden="true" class="visually-hidden">
  <h2>Search</h2>
  <p>${index}</p>
  <p>${escaped}</p>
</blockquote>`,
  );
}

export function addSearchToAssets({ outDir }: { outDir: string }) {
  const headers = join(outDir, "_headers");
  const link = `Link: <${endpoint}>; rel="search"; type="text/plain"; title="Search rtp2httpd.com"`;
  writeFileSync(headers, readFileSync(headers, "utf8").replace("/*\n", `/*\n  ${link}\n`));

  // The full bundle starts directly with the first document.
  const full = join(outDir, "llms-full.txt");
  writeFileSync(full, section + readFileSync(full, "utf8"));

  for (const file of globSync("**/*.md", { cwd: outDir })) {
    const path = join(outDir, file);
    const markdown = readFileSync(path, "utf8");
    // Keep the plugin's URL front matter at the beginning of each file.
    writeFileSync(path, markdown.replace(/^(---\n[\s\S]*?\n---\n)?/, `$&${pageSection}`));
  }
  writeFileSync(join(outDir, "404.md"), `${pageSection}# Page not found\n`);
}
