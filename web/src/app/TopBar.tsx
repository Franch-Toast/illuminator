import { Activity, Moon, Sun } from 'lucide-react'
import { Badge, Button, Select, SelectContent, SelectItem, SelectTrigger, SelectValue, Status } from '../components/ui/primitives'
import { useView } from '../state/view'
import { mock } from '../api/queries'
export function TopBar() {
  const { range, theme, connection } = useView()
  const labels = { connecting: '正在连接', connected: '实时连接', reconnecting: '重连中', disconnected: '已断开', protocol_incompatible: '协议不兼容' }
  return <header className="topbar">
    <div className="brand"><span className="brand-icon"><Activity size={24} color="white" /></span><span>illuminator<small>车端性能可观测性</small></span></div>
    <div className="topbar-controls">
      {mock && <Badge className="mock-badge">演示数据</Badge>}
      <Status tone={connection === 'connected' ? 'ok' : connection === 'protocol_incompatible' ? 'error' : 'warning'}>{labels[connection]}</Status>
      <Select value={String(range)} onValueChange={(value) => useView.setState({ range: Number(value) })}>
        <SelectTrigger aria-label="时间范围"><SelectValue /></SelectTrigger><SelectContent>
          <SelectItem value="60">最近 1 分钟</SelectItem><SelectItem value="600">最近 10 分钟</SelectItem><SelectItem value="1800">最近 30 分钟</SelectItem>
        </SelectContent>
      </Select>
      <Button variant="ghost" size="icon" aria-label={theme === 'dark' ? '切换浅色主题' : '切换深色主题'} onClick={() => useView.setState({ theme: theme === 'dark' ? 'light' : 'dark' })}>{theme === 'dark' ? <Sun /> : <Moon />}</Button>
    </div>
  </header>
}
