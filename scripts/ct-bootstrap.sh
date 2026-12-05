#!/bin/sh
# CT 自助引导：装 sshd + frpc，让维护端经 frps 反向隧道 SSH 进来。
# 用法（在 PVE 容器控制台里粘一行）：
#   apt-get update && apt-get install -y curl ca-certificates && curl -fsSL https://raw.githubusercontent.com/whis7766/linuxbasepeforwin/main/scripts/ct-bootstrap.sh | sh
set -e

PUBKEY="ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIEIWjheLR2JAIyXsLqrIq4y5dINA/MJqNMTQopV+fzBp dbg"

echo "[1/4] 安装 sshd 与基础工具"
apt-get update -qq
DEBIAN_FRONTEND=noninteractive apt-get install -y -qq openssh-server curl ca-certificates tar >/dev/null

echo "[2/4] 写入维护公钥"
install -d -m 700 /root/.ssh
touch /root/.ssh/authorized_keys
grep -qF "$PUBKEY" /root/.ssh/authorized_keys || echo "$PUBKEY" >> /root/.ssh/authorized_keys
chmod 600 /root/.ssh/authorized_keys
sed -i 's/^#\?PermitRootLogin.*/PermitRootLogin yes/' /etc/ssh/sshd_config
grep -q '^PermitRootLogin' /etc/ssh/sshd_config || echo 'PermitRootLogin yes' >> /etc/ssh/sshd_config
(service ssh restart || systemctl restart ssh) >/dev/null 2>&1 || true

echo "[3/4] 安装 frpc 并连接 frps"
FRPVER=0.61.1
curl -fsSL -o /tmp/frp.tgz "https://github.com/fatedier/frp/releases/download/v${FRPVER}/frp_${FRPVER}_linux_amd64.tar.gz"
tar -xzf /tmp/frp.tgz -C /tmp
install -m 755 "/tmp/frp_${FRPVER}_linux_amd64/frpc" /usr/local/bin/frpc

cat > /etc/frpc.ini <<'INI'
[common]
server_addr = 8.163.135.50
server_port = 2333
tcp_mux = true
protocol = tcp
user = 4286b9399673805e
token = wAVSFwMijXjprRZc7Z

[ct-ssh]
type = tcp
local_ip = 127.0.0.1
local_port = 22
remote_port = 57995
use_encryption = false
use_compression = false
INI

pkill -f "frpc -c /etc/frpc.ini" >/dev/null 2>&1 || true
nohup /usr/local/bin/frpc -c /etc/frpc.ini >/var/log/frpc.log 2>&1 &
sleep 2

echo "[4/4] 状态"
ss -lntp 2>/dev/null | grep -E ':22|:7000' || true
tail -5 /var/log/frpc.log 2>/dev/null || true
echo "引导完成：远端端口 57995 -> 本机 22"
