// Build for web as index and run files/tests/library.mjs on its directory.
// The browser reloads immediately after each message. No ordinary file writer
// may flush the library between extraction and the first reload.
import { print } from "ziran";
import { fileLibrary, workspace } from "ziran/files/workspace";
import { create, open } from "ziran/zip/zip";

const library = fileLibrary("zip-library-test");
const names = library.list().map((item) => item.name);
const song = "03 Test.wav";
if (!names.length) {
  const folder = workspace("zip-input");
  const made = create(folder.root(), "test.zip");
  made.writestr("music/test.wav", [0, 19, 255]);
  made.close();
  const archive = open(folder.root(), "test.zip");
  archive.extract("music/test.wav", library.root(), song);
  archive.close();
  print("written");
} else if (names.join() === song) {
  const reader = library.open(song, 3);
  if (reader.read(0, 3).join() !== "0,19,255") {
    throw new Error("wrong bytes");
  }
  reader.close();
  library.remove(song);
  const file = library.create("checked", 1);
  file.write([1]);
  file.finish();
  print("checked");
} else {
  if (names.join() !== "checked") {
    throw new Error("unexpected files");
  }
  library.remove("checked");
  print("cleared");
}
