# 第三方组件声明 / Third-Party Notices

CliJudge 以 MIT License 发布（见 `LICENSE`）。本项目链接或内嵌的第三方组件如下，
其版权与许可声明一并列出，以符合各自许可对二进制分发的要求。

## nlohmann/json 3.12.0

- 文件：`include/json.hpp`
- 许可：MIT（`SPDX-License-Identifier: MIT`）
- 版权：Copyright (c) 2013-2025 Niels Lohmann <https://nlohmann.me>
- 项目主页：https://github.com/nlohmann/json

`include/json.hpp` 内部还包含以下同样宽松许可的代码，原文件中的声明已保留：
Hedley（CC0-1.0）、Grisu2 浮点格式化（Copyright (c) 2009 Florian Loitsch，MIT）、
Bjoern Hoehrmann 的 UTF-8 解码器（MIT）。

```
MIT License

Copyright (c) 2013-2025 Niels Lohmann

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

## miniz 3.1.2

- 文件：`include/miniz/*`
- 许可：Public Domain（Unlicense，声明见各源文件末尾）
- 作者：Rich Geldreich <richgel99@gmail.com>
- 说明：其中的 PNG 写入函数源自 Alex Evans（2011），同样已释入公有领域。

公有领域代码无署名义务，此处列出仅为来源说明。

## 分发说明

- 本项目自身代码（`src/`、`include/` 中其余文件）为 MIT，版权归 dxx 所有。
- Release 附件与 npm 包随附本文件与 `LICENSE`。
