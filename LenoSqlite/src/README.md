# SQLite 3.55.0 amalgamation

LenoSqlite 的原生库源码，SQLite 官方推荐的 amalgamation 单文件发布形态。

- 上游源码（GitHub 镜像）：https://github.com/GNITOAHC/sqlite-amalgamation/tree/v3.55.0
- 上游项目：https://www.sqlite.org/
- 版本：`3.55.0`（`SQLITE_VERSION_NUMBER = 3055000`）
- 许可：SQLite 为 Public Domain

文件：

| 文件 | 说明 |
|---|---|
| `sqlite3.c` / `sqlite3.h` | 库主体与公开头文件（编译动态库只需要这两个） |
| `sqlite3ext.h` | 扩展/可装载扩展接口 |
| `shell.c` | sqlite3 命令行工具（构建 `sqlite3.dll`/`.so`/`.dylib` 时不需要） |

## 编译动态库

Linux：

```bash
gcc -shared -O2 -fPIC -static-libgcc -DSQLITE_THREADSAFE=1 \
  -o ../lib/linux/sqlite3.so sqlite3.c -lpthread -ldl -lm
```

Windows（MinGW）：

```bash
gcc -shared -O2 -static-libgcc -DSQLITE_THREADSAFE=1 \
  -o ../lib/win/sqlite3.dll sqlite3.c -lm
```

macOS（需要 Xcode Command Line Tools）：

```bash
clang -dynamiclib -O2 -fPIC -DSQLITE_THREADSAFE=1 \
  -o ../lib/mac/sqlite3.dylib sqlite3.c -lpthread
# 通用二进制：clang -arch arm64 -arch x86_64 ...
```
