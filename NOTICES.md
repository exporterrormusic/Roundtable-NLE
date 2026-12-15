# Third-Party Licenses

ROUNDTABLE incorporates third-party software, each under its own license.
The project itself is licensed under the GNU AGPLv3 (see `LICENSE.txt`).
The notices below satisfy the redistribution requirements of each included
third-party component and must accompany any distribution of ROUNDTABLE.

## Spine Runtimes (spine-cpp)

ROUNDTABLE integrates the `spine-cpp` runtime from Esoteric Software for
rendering Spine 2D skeletal animations. Distribution is permitted under
Section 2 of the Spine Editor License Agreement; the Spine Runtimes
License Agreement (Exhibit A of that agreement) is reproduced below in
full and is also available alongside the source at
[third_party/spine-cpp/LICENSE](third_party/spine-cpp/LICENSE).

The Spine Editor itself is licensed separately by Esoteric Software;
see http://esotericsoftware.com/spine-editor-license for current terms.

```
Spine Runtimes License Agreement
Last updated July 28, 2023. Replaces all prior versions.

Copyright (c) 2013-2023, Esoteric Software LLC

Integration of the Spine Runtimes into software or otherwise creating
derivative works of the Spine Runtimes is permitted under the terms and
conditions of Section 2 of the Spine Editor License Agreement:
http://esotericsoftware.com/spine-editor-license

Otherwise, it is permitted to integrate the Spine Runtimes into software or
otherwise create derivative works of the Spine Runtimes (collectively,
"Products"), provided that each user of the Products must obtain their own
Spine Editor license and redistribution of the Products in any form must
include this license and copyright notice.

THE SPINE RUNTIMES ARE PROVIDED BY ESOTERIC SOFTWARE LLC "AS IS" AND ANY
EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL ESOTERIC SOFTWARE LLC BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES,
BUSINESS INTERRUPTION, OR LOSS OF USE, DATA, OR PROFITS) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THE
SPINE RUNTIMES, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## RIFE (Practical-RIFE) optical-flow model

Optical Flow time interpolation runs the RIFE 4.9 frame-interpolation
network by hzwer, reimplemented as Vulkan compute shaders
(`shaders/rife_*.comp`, `src/gpu/TemporalInterpolator.cpp`). The trained
weights ship as `assets/models/rife/rife49.bin`, converted from the
Practical-RIFE `rife49.pth` checkpoint by `tools/rife/export_rife_weights.py`.
Source: https://github.com/hzwer/Practical-RIFE

```
MIT License

Copyright (c) 2021 hzwer

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
