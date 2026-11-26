import { Component, type ReactNode } from 'react'
import { Button } from '../components/ui/primitives'

export class PanelBoundary extends Component<{ children: ReactNode }, { error?: Error }> {
  state: { error?: Error } = {}

  static getDerivedStateFromError(error: Error) { return { error } }

  render() {
    if (!this.state.error) return this.props.children
    return <div className="alert alert-error" role="alert">
      <span>面板加载失败</span>
      <Button variant="outline" onClick={() => this.setState({ error: undefined })}>重试</Button>
    </div>
  }
}
