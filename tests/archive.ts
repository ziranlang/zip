import { print } from "ziran";
import { workspace } from "ziran/files/workspace";
import { beginBytes, create, open } from "ziran/zip/zip";

/* Writes an archive from files and texts, reads it back and refuses what is wrong. */
function check(what: string, value: boolean) {
  if (!value) {
    throw new Error(what);
  }
}

function refused(what: string, message: string, action: () => void) {
  let error = "";
  try {
    action();
  } catch (reason) {
    error = reason instanceof Error ? reason.message : String(reason);
  }
  check(what + ": " + error, error.includes(message));
}

const folder = workspace("zip-test");
const root = folder.root();

function put(name: string, size: number) {
  const file = folder.create(name, 200000);
  for (let at = 0; at < size; at += 50000) {
    const piece: number[] = [];
    for (let i = at; i < Math.min(size, at + 50000); i++) {
      piece.push((i * 31 + (i >> 8)) & 255);
    }
    file.write(piece);
  }
  file.finish();
}

put("photo.jpg", 150000);
const text = "Grüße 😀\n".repeat(3000);
const made = create(root, "made.zip");
made.write(root, "photo.jpg", "diary/photos/1.jpg");
made.writestr("diary/entries.json", text);
made.writestr("empty.txt", "");
made.writestr("bytes.bin", [0, 255, 7]);
made.writestr("view.bin", new Uint8Array([9, 8]));
check("not there yet", !folder.list().some((file) => file.name === "made.zip"));
made.close();
refused("closed", "archive is closed", () => made.writestr("late", "x"));

const archive = open(root, "made.zip");
check("ready " + archive.error(), archive.ready());
const entries = archive.entries();
check(
  "names",
  entries.map((entry) => entry.name).join() ===
    "diary/photos/1.jpg,diary/entries.json,empty.txt,bytes.bin,view.bin"
);
check("stored", entries[0].size === 150000 && entries[0].compressedSize === 150000);
check("compressed", entries[1].compressedSize < entries[1].size / 10);
check("text", archive.readText("diary/entries.json", 100000) === text);
check("empty", archive.readText("empty.txt") === "");
check("bytes", archive.readBytes("bytes.bin").join() === "0,255,7");
check("view", archive.readBytes("view.bin").join() === "9,8");
refused("text limit", "text exceeds its byte limit", () =>
  archive.readText("diary/photos/1.jpg")
);
refused("absent", "entry is absent", () => archive.readText("diary"));
check("still ready", archive.ready());
archive.extract("diary/photos/1.jpg", root, "copy.jpg");
archive.extract("diary/photos/1.jpg", root, "quick.jpg", { sync: false });
const left = folder.open("photo.jpg", 200000);
const right = folder.open("copy.jpg", 200000);
const quick = folder.open("quick.jpg", 200000);
check("copy size", right.size() === 150000);
for (let at = 0; at < 150000; at += 50000) {
  const piece = left.read(at, 50000).join();
  check("copy", piece === right.read(at, 50000).join());
  check("quick copy", piece === quick.read(at, 50000).join());
}
refused("exists", "destination exists", () =>
  archive.extract("diary/photos/1.jpg", root, "copy.jpg")
);
// SHA-256 of the bytes 0, 255, 7.
const digest = "92e469e6f34332f611f46cc5371592264628458db80d2a9c40310daec8384d23";
check("digest", archive.checkEntry("bytes.bin", 3, digest));
check("wrong size", !archive.checkEntry("bytes.bin", 4, digest));
check("checked", archive.extractChecked("bytes.bin", 3, digest, root, "copy.jpg"));
check("replaced", folder.open("copy.jpg", 10).size() === 3);
check(
  "unchanged",
  !archive.extractChecked("view.bin", 2, digest, root, "copy.jpg") &&
    folder.open("copy.jpg", 10).size() === 3
);
archive.close();
check("closed archive", !archive.ready() && archive.error() === "archive is closed");

for (const name of ["", "/a", "a/../b", "a\\b", "a/", "../a"]) {
  const writer = create(root, "bad.zip");
  refused("name " + name, "invalid entry name", () => writer.writestr(name, "x"));
}
const twice = create(root, "bad.zip");
twice.writestr("a", "x");
refused("twice", "already has that entry", () => twice.writestr("a", "y"));
const large = create(root, "bad.zip", { maxBytes: 1000 });
refused("large", "byte limit", () => large.write(root, "photo.jpg", "a"));
const texts = create(root, "bad.zip", { maxBytes: 1000 });
texts.writestr("a", "x".repeat(600));
refused("texts", "byte limit", () => texts.writestr("b", "x".repeat(600)));
const few = create(root, "bad.zip", { maxEntries: 1 });
few.writestr("a", "x");
refused("entries", "too many entries", () => few.writestr("b", "x"));
const missing = create(root, "bad.zip");
refused("missing", "regular file", () => missing.write(root, "none", "a"));
const given = create(root, "bad.zip");
given.abort();
refused("limits", "invalid archive limits", () =>
  create(root, "bad.zip", { maxBytes: 0 })
);
check(
  "nothing left",
  folder
    .list()
    .map((file) => file.name)
    .sort()
    .join() === "copy.jpg,made.zip,photo.jpg,quick.jpg"
);

// The same archive from memory.
const file = folder.open("made.zip", 1000000);
const buffer = beginBytes(file.size());
for (let at = 0; at < file.size(); at += 65536) {
  buffer?.append(file.read(at, 65536));
}
buffer?.finish()?.extract("diary/photos/1.jpg", root, "memory.jpg", { sync: false });
check("from memory", folder.open("memory.jpg", 200000).size() === 150000);

check("read limit", !open(root, "made.zip", { maxBytes: 1000 }).ready());
check("entry limit", !open(root, "made.zip", { maxEntries: 4 }).ready());
check(
  "more",
  open(root, "made.zip", { maxBytes: 2147483647, maxEntries: 65535 }).ready()
);
check("no archive", !open(root, "photo.jpg").ready());
check("no file", !open(root, "none.zip").ready());
const indexed = create(root, "indexed.zip");
for (let i = 0; i < 257; i++) {
  indexed.writestr("résumé/" + ((i * 73) % 257), String(i));
}
indexed.close();
const opened = open(root, "indexed.zip");
const rows = opened.entries();
for (let i = 0; i < rows.length; i++) {
  const key = "résumé/" + ((i * 73) % 257);
  check("entry order", rows[i].name === key);
  check("indexed read", opened.readText(key) === String(i));
}
check("all entries", rows.length === 257);
refused("case", "entry is absent", () => opened.readText("Résumé/0"));
check("still open", opened.readText("résumé/0") === "0");
opened.close();
const duplicate = create(root, "duplicate.zip");
for (let i = 0; i < 257; i++) {
  duplicate.writestr("entry/" + i, "");
}
refused("duplicate after growth", "already has that entry", () =>
  duplicate.writestr("entry/0", "")
);
folder.close();
print("zip: archives in files");
