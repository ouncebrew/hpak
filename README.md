# hpak

A Horizon OS package manager for Switch and Switch 2

Features:
 - Full package management with a clean console-first interface
   - Mouse mode, touch and various other functions are supported
 - Repos - use different repos for different packages
   - The only included repo is the Ouncebrew repo, which contains basic homebrew
 - Dependencies - Packages can depend upon others, even if they are from different repos
 - App images and video - View data and gameplay of apps and games


## FAQ
### How do I create a repo?

The sample repo is a good place to get started, but the best place is to look at the ouncebrew repo on GitHub


### I am a developer, how do I attach HPAK metadata to my releases?
To prepare your package for HPAK, there are a few simple steps that can be used.
First, attach the json to each release, named package.json, making any changes as needed
Second, if you want a icon, attach a icon.png/jpg to each release (PNG, JPG or JPEG only work)
The json file name is package.json, and should be attached with your release.
Versions must be x, x.x, x.x.x, or x.x.x.x, otherwise proper function is not guaranteed.
The required_deletions are deletions that are needed - put a directory there and it will delete it without a prompt.
The user deletions are deletions that are options - may include user data - user will always be prompted
Dependencies should be self-explanitory

```
{
    "title": "My App",
    "author": "Author Name",
    "version": "1.0.0",
    "description": "Short description of the app.",
    "details": "Longer details can go here.\n\nMultiple lines are supported.",
    "license": "GPLv3",
    "changelog": "Initial release.",
    "date": "23/11/2026 19:00",
    "dependencies": { "other-tool": "1.2.x" },
    "requiredDeletion": [],
    "userDeletion": []
}
```

### How do I restrict a package to one console?
In `repo.json` add `"platforms": ["switch1"]`, `["switch2"]` or both to the package entry.
HPAK only lists packages whose `platforms` include the console it is running on.
Entries without a `platforms` field are treated as Switch 2 only.

### Shipping seperate Switch 1 and Switch 2 builds
Give the repo entry a `variants` object keyed by console. HPAK then picks entry for the console it is running on.
Each variant may override `file`, `direct_url`, `path`, `installAs`, `version`, `filesize`, and `extracted`. Its `dependencies` are appended to the entry's shared ones.
`installAs` saves the downloaded `file` under another name.

Example:

```json
{
    "name": "example",
    "url": "https://github.com/example/example/releases/latest/download",
    "variants": {
        "switch1": {
            "file": "example-nx.nro",
            "installAs": "example.nro",
            "path": "sdmc:/switch/example/",
            "dependencies": { "nvk-dnro": "*" }
        },
        "switch2": {
            "file": "example-oz.nro",
            "installAs": "example.nro",
            "path": "sdmc:/switch/example/",
            "dependencies": { "ouncevk": "*", "cxx-runtime": "*" }
        }
    }
}
```

### What safety is there to protect against malicious packages?
HPAK has some install-time safety measures against malicious packages. It will refuse to delete anything that is deemed protected

### Does HPAK require internet?
Yes. If you want to be safe and still use HPAK, use 90DNS or set up your connection to allow *ouncebrew.org

### Where may I find repositories with packages?
There are 2 built in repositories, but you are free to find more. Beware of the risks of repositories and malicious packages, however.

### What is HPAK Licensed under?
GPLv3-only
