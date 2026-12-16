# R600 emulation for OS X 10.6 and 10.7

KiloScale is an attempt at emulating a supported GPU in Mac OS X 10.6 and 10.7
spitting back out Vulkan code so it runs on anything with a modern-enough GPU
(probably not well since the benchmark target is a RTX 4090 >_<)

## Why not a virgl-based approach?

virgl has a bunch of assumptions that basically translates to "your opengl is
mesa" so the work is basically just bitshuffling in the host. Mac OS X does
not use Mesa, so the option was basically to write a OSX-to-Mesa translator
that runs in the guest, or emulating an entire device using the host's GPU
horsepower. I chose the latter.

## What works?

Desktop and 3D works. 

![](docs/screenshots/snow-leopard-desktop.jpg)
![](docs/screenshots/lion-desktop.jpg)
![](docs/screenshots/snow-leopard-chess.jpg)
![](docs/screenshots/lion-chess.jpg)
![](docs/screenshots/snow-leopard-openarena.jpg)
![](docs/screenshots/snow-leopard-xonotic.jpg)
![](docs/screenshots/snow-leopard-2560x1440.jpg)
![](docs/screenshots/lion-2560x1440.jpg)
![](docs/screenshots/snow-leopard-core-image.jpg)

## What doesn't

Most notably, MSAA is 1x, there are still tons of graphical glitches. Do not
use this to transition your critical infra to a modern system (just ask your
agents it'd be easier)

## How much of this is Claudeslop

100%. `docs/` is too. This README is just about the only thing that isn't
Claudeslopped. This would have taken real human years to complete but I need
to sleep and eat. LLMs don't. I think that's why it's so revolutionary.

## why???

I had/have a mild obsession with this era of Mac OS X right now - the software
is still in the "we're just getting out of the 10.0 - 10.4 paradigm" era and
being migrated from Carbon to Cocoa, and the "feel" of software reflects that.
Logic Pro 9 is a great example of this - a Cocoa app that has tons of third
party Carbon slop on it via 3rd party AUs. Would be nice to use Logic Pro 9 on
something more powerful than my Macbook7,1 without having to look at eBay.

## the firmware situation

So you need _some_ firmware for the GPU to exist, so Claude did a bunch of 
reverse engineering for the HD 2600 XT's rom to make a comapatible clone for
functional purposes. It might work if you flash it on an actual card? Idk. 
In any case, there's a debate on whether LLM-directed reverse engineering work
counts as "cleanroom" or not, so I'm just leaving the code as MIT with the
rest of the project. Copyright and IP is, as the kids say, "fake and gay," in
my view, so IMO this is fine, but it might not hold for you and your situation.
I leave it up to you to judge that for yourself. Obviously if AMD came to me
telling me to take it down I'd have to oblige.

