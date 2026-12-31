import { deleteErrorMessage, modelsUsingKeptFiles, type DeleteModelResult } from '../../api';
import type { Translate } from '../../i18n';
import { formatBytes } from '../../modelPresentation';

export interface DeleteNotice {
  /** The model name, or `backend:<recipe>:<backend>`. */
  key: string;
  text: (t: Translate) => string;
  failed?: boolean;
}

type Listener = (notices: DeleteNotice[]) => void;

class DeleteNoticeStore {
  private notices: DeleteNotice[] = [];
  private listeners = new Set<Listener>();

  snapshot(): DeleteNotice[] {
    return this.notices;
  }

  subscribe(listener: Listener): () => void {
    this.listeners.add(listener);
    listener(this.notices);
    return () => { this.listeners.delete(listener); };
  }

  show(notice: DeleteNotice, autoClearMs?: number): void {
    this.set([...this.notices.filter(({ key }) => key !== notice.key), notice]);
    if (autoClearMs !== undefined) {
      setTimeout(() => this.set(this.notices.filter(item => item !== notice)), autoClearMs);
    }
  }

  showError(key: string, name: string, err: unknown): void {
    const error = deleteErrorMessage(err);
    this.show({ key, failed: true, text: t => t('Could not delete {name}: {error}', { name, error }) });
  }

  showKept(key: string, name: string, result: DeleteModelResult): void {
    const count = result.kept?.length;
    if (!count) return;
    const models = modelsUsingKeptFiles(result);
    const freed = result.bytes_freed;
    this.show({
      key,
      text: t => {
        const kept = count === 1
          ? t('Deleted {name}. 1 file or folder stays because it is used by {models}.', { name, models })
          : t('Deleted {name}. {count} files or folders stay because they are used by {models}.', { name, count, models });
        return freed === undefined ? kept : `${kept} ${t('Freed {size}.', { size: formatBytes(freed) })}`;
      },
    });
  }

  clear(key: string): void {
    this.set(this.notices.filter(notice => notice.key !== key));
  }

  dismiss(): void {
    this.set([]);
  }

  private set(notices: DeleteNotice[]): void {
    this.notices = notices;
    this.listeners.forEach(listener => listener(notices));
  }
}

export const deleteNoticeStore = new DeleteNoticeStore();
