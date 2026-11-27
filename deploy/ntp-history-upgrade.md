# 已运行的 Debian 12 设备升级 NTP 客户端历史

将新版 `embeded-web` 源码目录复制到设备，并在该目录下运行。

```bash
sudo bash deploy/update_ntp_history.sh "$PWD"
```

脚本先编译新程序，备份涉及的网页、CGI 和 NTP 采集组件，再安装并重启采集服务。成功后打印备份目录。采集服务启动或数据库检查失败时，脚本恢复旧文件和采集服务。

升级后在 Web 的「服务监控及报警」切换到「NTP 客户端历史」。历史从新版采集服务启动时开始累积，数据库位于 `/var/lib/ntp-client-history/history.sqlite3`。
